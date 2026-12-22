// =============================================================================
// native/render_targets.cpp -- see render_targets.h for the why and how
// =============================================================================

#include "render_targets.h"

#include "../players/split_screen.h"

#include <algorithm>
#include <atomic>
#include <mutex>
#include <string>
#include <unordered_set>

#include <rex/cvar.h>
#include <rex/logging.h>
#include <rex/ui/vulkan/util.h>

#include "guest.h"
#include "scan.h"
#include "widescreen.h"

REXCVAR_DECLARE(int32_t, anti_aliasing);      // effects/post_effects.cpp
REXCVAR_DECLARE(int32_t, render_resolution);  // effects/post_effects.cpp
REXCVAR_DECLARE(int32_t, render_scale);       // effects/post_effects.cpp

namespace native {

int RenderHeightSetting() { return RenderHeightSettingFor(REXCVAR_GET(render_resolution)); }

int RenderHeightSettingFor(int setting) {
  // The old step numbers (before 2026-11-07): 720p, 1080p, 1440p, 4K.
  constexpr int kOldSteps[4] = {720, 1080, 1440, 2160};
  int height = setting >= 0 && setting <= 3 ? kOldSteps[setting] : setting;
  if (setting < 0) height = widescreen::WindowPictureHeight();  // match the window (0 = unknown)
  if (height <= 0) height = 1080;
  return std::clamp(height, 360, 4320);
}

float RenderScaleSetting() {
  // The game's own picture is 720 rows high; we draw `height` rows, times
  // the Render Scale percentage (post_effects.cpp render_scale; at least 200
  // rows: the HUD's smallest text stops being readable below that).
  const int percent = std::clamp(int(REXCVAR_GET(render_scale)), 25, 100);
  const int height = std::max(RenderHeightSetting() * percent / 100, std::min(RenderHeightSetting(), 200));
  return float(height) / 720.0f;
}

namespace {
// The multisampled depth copy's shaders (SPIR-V, compiled at build time from
// shaders/depth_copy.*).
constexpr uint32_t kDepthCopyVs[] =
#include "depth_copy.vert.h"
    ;
constexpr uint32_t kDepthCopyFs[] =
#include "depth_copy.frag.h"
    ;
constexpr uint32_t kDepthCopySingleFs[] =
#include "depth_copy_single.frag.h"
    ;
// Split screen, three players' blurred sides (shaders/split_sides.frag).
constexpr uint32_t kSplitSidesFs[] =
#include "split_sides.frag.h"
    ;
struct SplitSidesParams {  // = SidesPush in split_sides.frag
  float frame_width, row_top, row_height, view_left, view_right;
};

// Push constants of the depth copy (shaders/depth_copy.frag): xy = source
// pixel minus destination pixel, z = the Vulkan sample to read.
struct DepthCopyParams {
  int32_t offset_x, offset_y, sample, shrink;  // shrink 0 = 1 (LayerDepth: 2 or 4)
};

// Which Vulkan sample holds the Xbox's sample `xbox` (the emulator's mapping,
// SpirvShaderTranslator::FSI_LoadSampleMask in the SDK): the Xbox counts 2x
// samples top, bottom and 4x ones top-left, bottom-left, top-right,
// bottom-right; Vulkan's standard patterns are bottom-right, top-left (2x)
// and top-left, top-right, bottom-left, bottom-right (4x).
// An 8x surface exists only through the anti-aliasing setting (the Xbox has
// no 8x): its sample 0 stands in for the Xbox's.
int32_t VulkanSampleOf(uint32_t xbox, VkSampleCountFlagBits samples) {
  static constexpr int32_t k2x[2] = {1, 0};
  static constexpr int32_t k4x[4] = {0, 2, 1, 3};
  if (samples == VK_SAMPLE_COUNT_8_BIT) return 0;
  return samples == VK_SAMPLE_COUNT_4_BIT ? k4x[xbox & 3] : k2x[xbox & 1];
}

std::atomic<int> g_max_samples{1};  // MaxSurfaceSamples()
}  // namespace

using rex::ui::vulkan::VulkanDevice;

int MaxSurfaceSamples() { return g_max_samples.load(); }

namespace {

// Every time (scan.h counts it; the first time = banner + photo).
void ReportOnce(const std::string& what) { native::scan::NewGap(what); }

// The guest address of a texture's pixels (its fetch constant's word 1, bits
// 12-31), which identifies a resolve destination: the texture object the
// game resolves into and the one it later samples describe the same memory.
// Made physical: D3D texture objects hold virtual addresses, D3D's copy of
// the GPU fetch constants physical ones (guest.h, PhysicalAddress).
uint32_t TextureKey(const GuestTexture& t) {
  return guest::PhysicalAddress(t.fetch[1] & 0xFFFFF000u);
}

// A texture fetch constant's format (word 1, bits 0-5: xenos::TextureFormat).
uint32_t TextureFormatOf(const GuestTexture& t) { return t.fetch[1] & 0x3F; }
constexpr uint32_t kFormat24_8 = 22, kFormat24_8Float = 23;  // depth + stencil

// Its size (fetch word 2 for 2D textures: width - 1 in bits 0-12, height - 1
// in bits 13-25).
void TextureSize(const GuestTexture& t, uint32_t& width, uint32_t& height) {
  width = (t.fetch[2] & 0x1FFF) + 1;
  height = ((t.fetch[2] >> 13) & 0x1FFF) + 1;
}

// What a layout is used for: the stages and accesses on either side of a
// transition (Transition()).
struct LayoutUse {
  VkPipelineStageFlags stages;
  VkAccessFlags writes;  // what a later user must wait for
  VkAccessFlags access;  // what a user in this layout does
};
LayoutUse UseOf(VkImageLayout layout) {
  switch (layout) {
    case VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL:
      return {VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT, VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT,
              VK_ACCESS_COLOR_ATTACHMENT_READ_BIT | VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT};
    case VK_IMAGE_LAYOUT_DEPTH_STENCIL_ATTACHMENT_OPTIMAL:
      return {VK_PIPELINE_STAGE_EARLY_FRAGMENT_TESTS_BIT |
                  VK_PIPELINE_STAGE_LATE_FRAGMENT_TESTS_BIT,
              VK_ACCESS_DEPTH_STENCIL_ATTACHMENT_WRITE_BIT,
              VK_ACCESS_DEPTH_STENCIL_ATTACHMENT_READ_BIT |
                  VK_ACCESS_DEPTH_STENCIL_ATTACHMENT_WRITE_BIT};
    case VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL:
      return {VK_PIPELINE_STAGE_TRANSFER_BIT, 0, VK_ACCESS_TRANSFER_READ_BIT};
    case VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL:
      return {VK_PIPELINE_STAGE_TRANSFER_BIT, VK_ACCESS_TRANSFER_WRITE_BIT,
              VK_ACCESS_TRANSFER_WRITE_BIT};
    case VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL:
      return {VK_PIPELINE_STAGE_FRAGMENT_SHADER_BIT, 0, VK_ACCESS_SHADER_READ_BIT};
    default:  // UNDEFINED: nothing to wait for
      return {VK_PIPELINE_STAGE_TOP_OF_PIPE_BIT, 0, 0};
  }
}

VkImageAspectFlags AspectOf(bool depth) {
  return depth ? VK_IMAGE_ASPECT_DEPTH_BIT | VK_IMAGE_ASPECT_STENCIL_BIT
               : VK_IMAGE_ASPECT_COLOR_BIT;
}

}  // namespace

RenderTargets::RenderTargets(const VulkanDevice* device, VkFormat colour_format,
                             VkFormat depth_format)
    : device_(device), colour_format_(colour_format), depth_format_(depth_format) {}

RenderTargets::~RenderTargets() {
  const VulkanDevice::Functions& dfn = device_->functions();
  const VkDevice device = device_->device();
  for (auto& [key, image] : surfaces_) DestroyImage(image);
  for (auto& [key, image] : textures_) DestroyImage(image);
  for (auto& [key, image] : depth_copies_) DestroyImage(image);
  for (auto& [key, image] : stencil_copies_) DestroyImage(image);
  if (staging_.buffer) vmaDestroyBuffer(allocator_, staging_.buffer, staging_.allocation);
  for (Buffer& b : buffer_graveyard_) vmaDestroyBuffer(allocator_, b.buffer, b.allocation);
  for (Image& image : scratch_depth_) DestroyImage(image);
  for (Image& image : views_) DestroyImage(image);
  DestroyImage(layer_);
  DestroyImage(layer_depth_);
  DestroyImage(layer_stencil_);
  for (Image& image : image_graveyard_) DestroyImage(image);
  for (Framebuffer& fb : framebuffers_) dfn.vkDestroyFramebuffer(device, fb.framebuffer, nullptr);
  for (Framebuffer& fb : framebuffer_graveyard_) {
    dfn.vkDestroyFramebuffer(device, fb.framebuffer, nullptr);
  }
  for (VkRenderPass pass : render_passes_) {
    if (pass) dfn.vkDestroyRenderPass(device, pass, nullptr);
  }
  if (copy_pipeline_) dfn.vkDestroyPipeline(device, copy_pipeline_, nullptr);
  if (copy_pipeline_single_) dfn.vkDestroyPipeline(device, copy_pipeline_single_, nullptr);
  if (copy_layout_) dfn.vkDestroyPipelineLayout(device, copy_layout_, nullptr);
  if (copy_pool_) dfn.vkDestroyDescriptorPool(device, copy_pool_, nullptr);
  if (copy_set_layout_) dfn.vkDestroyDescriptorSetLayout(device, copy_set_layout_, nullptr);
  if (copy_sampler_) dfn.vkDestroySampler(device, copy_sampler_, nullptr);
  if (copy_pass_) dfn.vkDestroyRenderPass(device, copy_pass_, nullptr);
  if (sides_pipeline_) dfn.vkDestroyPipeline(device, sides_pipeline_, nullptr);
  if (sides_layout_) dfn.vkDestroyPipelineLayout(device, sides_layout_, nullptr);
  if (sides_pool_) dfn.vkDestroyDescriptorPool(device, sides_pool_, nullptr);
  if (sides_set_layout_) dfn.vkDestroyDescriptorSetLayout(device, sides_set_layout_, nullptr);
  if (sides_sampler_) dfn.vkDestroySampler(device, sides_sampler_, nullptr);
  if (sides_pass_) dfn.vkDestroyRenderPass(device, sides_pass_, nullptr);
  if (allocator_) vmaDestroyAllocator(allocator_);
}

bool RenderTargets::Initialize() {
  allocator_ = rex::ui::vulkan::CreateVmaAllocator(device_, true);
  if (!allocator_) {
    return false;
  }
  // Core Vulkan 1.0 commands the SDK's function table doesn't load.
  const auto& ifn = device_->vulkan_instance()->functions();
  cmd_copy_image_ = reinterpret_cast<PFN_vkCmdCopyImage>(
      ifn.vkGetDeviceProcAddr(device_->device(), "vkCmdCopyImage"));
  cmd_clear_depth_stencil_image_ = reinterpret_cast<PFN_vkCmdClearDepthStencilImage>(
      ifn.vkGetDeviceProcAddr(device_->device(), "vkCmdClearDepthStencilImage"));
  cmd_resolve_image_ = reinterpret_cast<PFN_vkCmdResolveImage>(
      ifn.vkGetDeviceProcAddr(device_->device(), "vkCmdResolveImage"));
  cmd_blit_image_ = reinterpret_cast<PFN_vkCmdBlitImage>(
      ifn.vkGetDeviceProcAddr(device_->device(), "vkCmdBlitImage"));
  free_descriptor_sets_ = reinterpret_cast<PFN_vkFreeDescriptorSets>(
      ifn.vkGetDeviceProcAddr(device_->device(), "vkFreeDescriptorSets"));
  if (!cmd_copy_image_ || !cmd_clear_depth_stencil_image_ || !cmd_resolve_image_ ||
      !free_descriptor_sets_) {
    return false;
  }

  // The sample counts this GPU can give a surface: drawn into (colour, depth
  // and stencil), and its depth and stencil read by the depth copy shader.
  // Vulkan promises 1x and 4x for all of these; 2x is near universal.
  {
    const VulkanDevice::Properties& props = device_->properties();
    VkFormatProperties depth_features;
    ifn.vkGetPhysicalDeviceFormatProperties(device_->physical_device(), depth_format_,
                                            &depth_features);
    const bool depth_sampled =
        (depth_features.optimalTilingFeatures & VK_FORMAT_FEATURE_SAMPLED_IMAGE_BIT) != 0;
    msaa_supported_ = VK_SAMPLE_COUNT_1_BIT;
    if (depth_sampled) {
      msaa_supported_ |= props.framebufferColorSampleCounts & props.framebufferDepthSampleCounts &
                         props.framebufferStencilSampleCounts &
                         props.sampledImageDepthSampleCounts &
                         props.sampledImageStencilSampleCounts &
                         (VK_SAMPLE_COUNT_2_BIT | VK_SAMPLE_COUNT_4_BIT | VK_SAMPLE_COUNT_8_BIT);
    }
  }

  // Both attachments keep their contents across passes (loaded and stored)
  // and stay in their attachment layouts; the transitions around passes are
  // explicit barriers (Transition()), so no subpass dependencies are needed.
  // One pass per sample count: a pipeline must match its pass's.
  VkAttachmentDescription attachments[2]{};
  attachments[0].format = colour_format_;
  attachments[0].samples = VK_SAMPLE_COUNT_1_BIT;
  attachments[0].loadOp = VK_ATTACHMENT_LOAD_OP_LOAD;
  attachments[0].storeOp = VK_ATTACHMENT_STORE_OP_STORE;
  attachments[0].stencilLoadOp = VK_ATTACHMENT_LOAD_OP_DONT_CARE;
  attachments[0].stencilStoreOp = VK_ATTACHMENT_STORE_OP_DONT_CARE;
  attachments[0].initialLayout = VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL;
  attachments[0].finalLayout = VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL;
  attachments[1] = attachments[0];
  attachments[1].format = depth_format_;
  attachments[1].stencilLoadOp = VK_ATTACHMENT_LOAD_OP_LOAD;
  attachments[1].stencilStoreOp = VK_ATTACHMENT_STORE_OP_STORE;
  attachments[1].initialLayout = VK_IMAGE_LAYOUT_DEPTH_STENCIL_ATTACHMENT_OPTIMAL;
  attachments[1].finalLayout = VK_IMAGE_LAYOUT_DEPTH_STENCIL_ATTACHMENT_OPTIMAL;
  VkAttachmentReference colour_ref{0, VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL};
  VkAttachmentReference depth_ref{1, VK_IMAGE_LAYOUT_DEPTH_STENCIL_ATTACHMENT_OPTIMAL};
  VkSubpassDescription subpass{};
  subpass.pipelineBindPoint = VK_PIPELINE_BIND_POINT_GRAPHICS;
  subpass.colorAttachmentCount = 1;
  subpass.pColorAttachments = &colour_ref;
  subpass.pDepthStencilAttachment = &depth_ref;
  VkRenderPassCreateInfo info{VK_STRUCTURE_TYPE_RENDER_PASS_CREATE_INFO};
  info.attachmentCount = 2;
  info.pAttachments = attachments;
  info.subpassCount = 1;
  info.pSubpasses = &subpass;
  const VkSampleCountFlagBits counts[4] = {VK_SAMPLE_COUNT_1_BIT, VK_SAMPLE_COUNT_2_BIT,
                                           VK_SAMPLE_COUNT_4_BIT, VK_SAMPLE_COUNT_8_BIT};
  for (VkSampleCountFlagBits samples : counts) {
    if (!(msaa_supported_ & samples)) {
      continue;
    }
    attachments[0].samples = attachments[1].samples = samples;
    if (device_->functions().vkCreateRenderPass(device_->device(), &info, nullptr,
                                                &render_passes_[SampleIndex(samples)]) !=
        VK_SUCCESS) {
      return false;
    }
  }
  // Multisampled surfaces need the depth copy shader for their depth
  // resolves; without it, none.
  if (msaa_supported_ != VK_SAMPLE_COUNT_1_BIT && !CreateDepthCopyPipeline()) {
    REXLOG_WARN("NativeRenderer: no depth copy shader: surfaces drawn without MSAA");
    msaa_supported_ = VK_SAMPLE_COUNT_1_BIT;
  }
  if (!CreateSidesPipeline()) {
    REXLOG_WARN("NativeRenderer: no blurred-sides shader: split screen's three-player sides stay black");
  }
  int max_samples = 1;
  for (int n : {2, 4, 8}) {
    if (msaa_supported_ & VkSampleCountFlags(n)) max_samples = n;
  }
  g_max_samples.store(max_samples);
  REXLOG_INFO("NativeRenderer: MSAA up to {}x on this GPU", max_samples);
  return true;
}

bool RenderTargets::CreateDepthCopyPipeline() {
  const VulkanDevice::Functions& dfn = device_->functions();
  const VkDevice device = device_->device();
  // The pass: the depth copy (R32F) and the stencil copy (R8) as two colour
  // attachments, loaded (only the resolve's rectangle is written) and
  // stored, kept in COLOR_ATTACHMENT_OPTIMAL like the surfaces' passes.
  VkAttachmentDescription attachments[2]{};
  for (uint32_t i = 0; i < 2; ++i) {
    attachments[i].format = i == 0 ? VK_FORMAT_R32_SFLOAT : VK_FORMAT_R8_UNORM;
    attachments[i].samples = VK_SAMPLE_COUNT_1_BIT;
    attachments[i].loadOp = VK_ATTACHMENT_LOAD_OP_LOAD;
    attachments[i].storeOp = VK_ATTACHMENT_STORE_OP_STORE;
    attachments[i].stencilLoadOp = VK_ATTACHMENT_LOAD_OP_DONT_CARE;
    attachments[i].stencilStoreOp = VK_ATTACHMENT_STORE_OP_DONT_CARE;
    attachments[i].initialLayout = VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL;
    attachments[i].finalLayout = VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL;
  }
  const VkAttachmentReference refs[2] = {{0, VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL},
                                         {1, VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL}};
  VkSubpassDescription subpass{};
  subpass.pipelineBindPoint = VK_PIPELINE_BIND_POINT_GRAPHICS;
  subpass.colorAttachmentCount = 2;
  subpass.pColorAttachments = refs;
  VkRenderPassCreateInfo pass_info{VK_STRUCTURE_TYPE_RENDER_PASS_CREATE_INFO};
  pass_info.attachmentCount = 2;
  pass_info.pAttachments = attachments;
  pass_info.subpassCount = 1;
  pass_info.pSubpasses = &subpass;
  if (dfn.vkCreateRenderPass(device, &pass_info, nullptr, &copy_pass_) != VK_SUCCESS) {
    return false;
  }
  // Its inputs: the depth and the stencil of the multisampled surface, read
  // one sample at a time (texelFetch: no filtering; the sampler is required
  // by the binding type only).
  VkSamplerCreateInfo sampler_info{VK_STRUCTURE_TYPE_SAMPLER_CREATE_INFO};
  sampler_info.magFilter = sampler_info.minFilter = VK_FILTER_NEAREST;
  sampler_info.addressModeU = sampler_info.addressModeV = sampler_info.addressModeW =
      VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_EDGE;
  if (dfn.vkCreateSampler(device, &sampler_info, nullptr, &copy_sampler_) != VK_SUCCESS) {
    return false;
  }
  VkDescriptorSetLayoutBinding bindings[2]{};
  for (uint32_t i = 0; i < 2; ++i) {
    bindings[i].binding = i;
    bindings[i].descriptorType = VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER;
    bindings[i].descriptorCount = 1;
    bindings[i].stageFlags = VK_SHADER_STAGE_FRAGMENT_BIT;
  }
  VkDescriptorSetLayoutCreateInfo set_info{VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_CREATE_INFO};
  set_info.bindingCount = 2;
  set_info.pBindings = bindings;
  if (dfn.vkCreateDescriptorSetLayout(device, &set_info, nullptr, &copy_set_layout_) !=
      VK_SUCCESS) {
    return false;
  }
  // One set per depth image (a hub frame has one or two, plus the scratch
  // depths); retired images keep theirs until the GPU is done, hence room.
  const VkDescriptorPoolSize pool_size{VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, 2 * 64};
  VkDescriptorPoolCreateInfo pool_info{VK_STRUCTURE_TYPE_DESCRIPTOR_POOL_CREATE_INFO};
  pool_info.flags = VK_DESCRIPTOR_POOL_CREATE_FREE_DESCRIPTOR_SET_BIT;
  pool_info.maxSets = 64;
  pool_info.poolSizeCount = 1;
  pool_info.pPoolSizes = &pool_size;
  if (dfn.vkCreateDescriptorPool(device, &pool_info, nullptr, &copy_pool_) != VK_SUCCESS) {
    return false;
  }
  const VkPushConstantRange push{VK_SHADER_STAGE_FRAGMENT_BIT, 0, sizeof(DepthCopyParams)};
  VkPipelineLayoutCreateInfo layout_info{VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO};
  layout_info.setLayoutCount = 1;
  layout_info.pSetLayouts = &copy_set_layout_;
  layout_info.pushConstantRangeCount = 1;
  layout_info.pPushConstantRanges = &push;
  if (dfn.vkCreatePipelineLayout(device, &layout_info, nullptr, &copy_layout_) != VK_SUCCESS) {
    return false;
  }
  // The pipeline: one full-screen triangle (no vertex buffer), both outputs
  // written as they are, viewport and scissor set per copy.
  // Two of them: for multisampled sources (sampler2DMS) and 1x ones.
  VkShaderModule vs = rex::ui::vulkan::util::CreateShaderModule(device_, kDepthCopyVs,
                                                                sizeof(kDepthCopyVs));
  for (int single = 0; single < 2; ++single) {
  VkShaderModule fs = single ? rex::ui::vulkan::util::CreateShaderModule(
                                   device_, kDepthCopySingleFs, sizeof(kDepthCopySingleFs))
                             : rex::ui::vulkan::util::CreateShaderModule(device_, kDepthCopyFs,
                                                                         sizeof(kDepthCopyFs));
  VkPipeline& pipeline = single ? copy_pipeline_single_ : copy_pipeline_;
  if (vs && fs) {
    VkPipelineShaderStageCreateInfo stages[2]{};
    for (uint32_t i = 0; i < 2; ++i) {
      stages[i].sType = VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO;
      stages[i].stage = i == 0 ? VK_SHADER_STAGE_VERTEX_BIT : VK_SHADER_STAGE_FRAGMENT_BIT;
      stages[i].module = i == 0 ? vs : fs;
      stages[i].pName = "main";
    }
    VkPipelineVertexInputStateCreateInfo vertex_input{
        VK_STRUCTURE_TYPE_PIPELINE_VERTEX_INPUT_STATE_CREATE_INFO};
    VkPipelineInputAssemblyStateCreateInfo input_assembly{
        VK_STRUCTURE_TYPE_PIPELINE_INPUT_ASSEMBLY_STATE_CREATE_INFO};
    input_assembly.topology = VK_PRIMITIVE_TOPOLOGY_TRIANGLE_LIST;
    VkPipelineViewportStateCreateInfo viewport{
        VK_STRUCTURE_TYPE_PIPELINE_VIEWPORT_STATE_CREATE_INFO};
    viewport.viewportCount = 1;
    viewport.scissorCount = 1;
    VkPipelineRasterizationStateCreateInfo raster{
        VK_STRUCTURE_TYPE_PIPELINE_RASTERIZATION_STATE_CREATE_INFO};
    raster.polygonMode = VK_POLYGON_MODE_FILL;
    raster.cullMode = VK_CULL_MODE_NONE;
    raster.lineWidth = 1.0f;
    VkPipelineMultisampleStateCreateInfo multisample{
        VK_STRUCTURE_TYPE_PIPELINE_MULTISAMPLE_STATE_CREATE_INFO};
    multisample.rasterizationSamples = VK_SAMPLE_COUNT_1_BIT;
    VkPipelineColorBlendAttachmentState blend_attachments[2]{};
    blend_attachments[0].colorWriteMask = blend_attachments[1].colorWriteMask =
        VK_COLOR_COMPONENT_R_BIT;
    VkPipelineColorBlendStateCreateInfo blend{
        VK_STRUCTURE_TYPE_PIPELINE_COLOR_BLEND_STATE_CREATE_INFO};
    blend.attachmentCount = 2;
    blend.pAttachments = blend_attachments;
    const VkDynamicState dynamic_states[] = {VK_DYNAMIC_STATE_VIEWPORT,
                                             VK_DYNAMIC_STATE_SCISSOR};
    VkPipelineDynamicStateCreateInfo dynamic{
        VK_STRUCTURE_TYPE_PIPELINE_DYNAMIC_STATE_CREATE_INFO};
    dynamic.dynamicStateCount = 2;
    dynamic.pDynamicStates = dynamic_states;
    VkGraphicsPipelineCreateInfo info{VK_STRUCTURE_TYPE_GRAPHICS_PIPELINE_CREATE_INFO};
    info.stageCount = 2;
    info.pStages = stages;
    info.pVertexInputState = &vertex_input;
    info.pInputAssemblyState = &input_assembly;
    info.pViewportState = &viewport;
    info.pRasterizationState = &raster;
    info.pMultisampleState = &multisample;
    info.pColorBlendState = &blend;
    info.pDynamicState = &dynamic;
    info.layout = copy_layout_;
    info.renderPass = copy_pass_;
    if (dfn.vkCreateGraphicsPipelines(device, VK_NULL_HANDLE, 1, &info, nullptr, &pipeline) !=
        VK_SUCCESS) {
      pipeline = VK_NULL_HANDLE;
    }
  }
  if (fs) dfn.vkDestroyShaderModule(device, fs, nullptr);
  }
  if (vs) dfn.vkDestroyShaderModule(device, vs, nullptr);
  return copy_pipeline_ != VK_NULL_HANDLE;
}

bool RenderTargets::CreateSidesPipeline() {
  const VulkanDevice::Functions& dfn = device_->functions();
  const VkDevice device = device_->device();
  // The pass: a surface's colour alone (1x), loaded and stored, kept in
  // COLOR_ATTACHMENT_OPTIMAL like the surfaces' own passes.
  VkAttachmentDescription attachment{};
  attachment.format = colour_format_;
  attachment.samples = VK_SAMPLE_COUNT_1_BIT;
  attachment.loadOp = VK_ATTACHMENT_LOAD_OP_LOAD;
  attachment.storeOp = VK_ATTACHMENT_STORE_OP_STORE;
  attachment.stencilLoadOp = VK_ATTACHMENT_LOAD_OP_DONT_CARE;
  attachment.stencilStoreOp = VK_ATTACHMENT_STORE_OP_DONT_CARE;
  attachment.initialLayout = attachment.finalLayout = VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL;
  const VkAttachmentReference ref{0, VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL};
  VkSubpassDescription subpass{};
  subpass.pipelineBindPoint = VK_PIPELINE_BIND_POINT_GRAPHICS;
  subpass.colorAttachmentCount = 1;
  subpass.pColorAttachments = &ref;
  VkRenderPassCreateInfo pass_info{VK_STRUCTURE_TYPE_RENDER_PASS_CREATE_INFO};
  pass_info.attachmentCount = 1;
  pass_info.pAttachments = &attachment;
  pass_info.subpassCount = 1;
  pass_info.pSubpasses = &subpass;
  if (dfn.vkCreateRenderPass(device, &pass_info, nullptr, &sides_pass_) != VK_SUCCESS) return false;
  VkSamplerCreateInfo sampler_info{VK_STRUCTURE_TYPE_SAMPLER_CREATE_INFO};
  sampler_info.magFilter = sampler_info.minFilter = VK_FILTER_LINEAR;
  sampler_info.addressModeU = sampler_info.addressModeV = sampler_info.addressModeW =
      VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_EDGE;
  if (dfn.vkCreateSampler(device, &sampler_info, nullptr, &sides_sampler_) != VK_SUCCESS) return false;
  VkDescriptorSetLayoutBinding binding{};
  binding.binding = 0;
  binding.descriptorType = VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER;
  binding.descriptorCount = 1;
  binding.stageFlags = VK_SHADER_STAGE_FRAGMENT_BIT;
  VkDescriptorSetLayoutCreateInfo set_info{VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_CREATE_INFO};
  set_info.bindingCount = 1;
  set_info.pBindings = &binding;
  if (dfn.vkCreateDescriptorSetLayout(device, &set_info, nullptr, &sides_set_layout_) != VK_SUCCESS) {
    return false;
  }
  const VkDescriptorPoolSize pool_size{VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, 32};
  VkDescriptorPoolCreateInfo pool_info{VK_STRUCTURE_TYPE_DESCRIPTOR_POOL_CREATE_INFO};
  pool_info.maxSets = 32;
  pool_info.poolSizeCount = 1;
  pool_info.pPoolSizes = &pool_size;
  if (dfn.vkCreateDescriptorPool(device, &pool_info, nullptr, &sides_pool_) != VK_SUCCESS) return false;
  const VkPushConstantRange push{VK_SHADER_STAGE_FRAGMENT_BIT, 0, sizeof(SplitSidesParams)};
  VkPipelineLayoutCreateInfo layout_info{VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO};
  layout_info.setLayoutCount = 1;
  layout_info.pSetLayouts = &sides_set_layout_;
  layout_info.pushConstantRangeCount = 1;
  layout_info.pPushConstantRanges = &push;
  if (dfn.vkCreatePipelineLayout(device, &layout_info, nullptr, &sides_layout_) != VK_SUCCESS) return false;
  // depth_copy.vert's full-screen triangle; the scissor picks each side.
  VkShaderModule vs = rex::ui::vulkan::util::CreateShaderModule(device_, kDepthCopyVs, sizeof(kDepthCopyVs));
  VkShaderModule fs = rex::ui::vulkan::util::CreateShaderModule(device_, kSplitSidesFs, sizeof(kSplitSidesFs));
  if (vs && fs) {
    VkPipelineShaderStageCreateInfo stages[2]{};
    for (uint32_t i = 0; i < 2; ++i) {
      stages[i].sType = VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO;
      stages[i].stage = i == 0 ? VK_SHADER_STAGE_VERTEX_BIT : VK_SHADER_STAGE_FRAGMENT_BIT;
      stages[i].module = i == 0 ? vs : fs;
      stages[i].pName = "main";
    }
    VkPipelineVertexInputStateCreateInfo vertex_input{VK_STRUCTURE_TYPE_PIPELINE_VERTEX_INPUT_STATE_CREATE_INFO};
    VkPipelineInputAssemblyStateCreateInfo input_assembly{
        VK_STRUCTURE_TYPE_PIPELINE_INPUT_ASSEMBLY_STATE_CREATE_INFO};
    input_assembly.topology = VK_PRIMITIVE_TOPOLOGY_TRIANGLE_LIST;
    VkPipelineViewportStateCreateInfo viewport{VK_STRUCTURE_TYPE_PIPELINE_VIEWPORT_STATE_CREATE_INFO};
    viewport.viewportCount = 1;
    viewport.scissorCount = 1;
    VkPipelineRasterizationStateCreateInfo raster{VK_STRUCTURE_TYPE_PIPELINE_RASTERIZATION_STATE_CREATE_INFO};
    raster.polygonMode = VK_POLYGON_MODE_FILL;
    raster.cullMode = VK_CULL_MODE_NONE;
    raster.lineWidth = 1.0f;
    VkPipelineMultisampleStateCreateInfo multisample{VK_STRUCTURE_TYPE_PIPELINE_MULTISAMPLE_STATE_CREATE_INFO};
    multisample.rasterizationSamples = VK_SAMPLE_COUNT_1_BIT;
    VkPipelineColorBlendAttachmentState blend_attachment{};
    blend_attachment.colorWriteMask = VK_COLOR_COMPONENT_R_BIT | VK_COLOR_COMPONENT_G_BIT |
                                      VK_COLOR_COMPONENT_B_BIT | VK_COLOR_COMPONENT_A_BIT;
    VkPipelineColorBlendStateCreateInfo blend{VK_STRUCTURE_TYPE_PIPELINE_COLOR_BLEND_STATE_CREATE_INFO};
    blend.attachmentCount = 1;
    blend.pAttachments = &blend_attachment;
    const VkDynamicState dynamic_states[] = {VK_DYNAMIC_STATE_VIEWPORT, VK_DYNAMIC_STATE_SCISSOR};
    VkPipelineDynamicStateCreateInfo dynamic{VK_STRUCTURE_TYPE_PIPELINE_DYNAMIC_STATE_CREATE_INFO};
    dynamic.dynamicStateCount = 2;
    dynamic.pDynamicStates = dynamic_states;
    VkGraphicsPipelineCreateInfo info{VK_STRUCTURE_TYPE_GRAPHICS_PIPELINE_CREATE_INFO};
    info.stageCount = 2;
    info.pStages = stages;
    info.pVertexInputState = &vertex_input;
    info.pInputAssemblyState = &input_assembly;
    info.pViewportState = &viewport;
    info.pRasterizationState = &raster;
    info.pMultisampleState = &multisample;
    info.pColorBlendState = &blend;
    info.pDynamicState = &dynamic;
    info.layout = sides_layout_;
    info.renderPass = sides_pass_;
    if (dfn.vkCreateGraphicsPipelines(device, VK_NULL_HANDLE, 1, &info, nullptr, &sides_pipeline_) != VK_SUCCESS) {
      sides_pipeline_ = VK_NULL_HANDLE;
    }
  }
  if (fs) dfn.vkDestroyShaderModule(device, fs, nullptr);
  if (vs) dfn.vkDestroyShaderModule(device, vs, nullptr);
  return sides_pipeline_ != VK_NULL_HANDLE;
}

void RenderTargets::DrawBlurredSides(Image& out, Image& view, float row_top, float row_height,
                                     float view_left, float view_right, VkCommandBuffer cmd) {
  if (!sides_pipeline_ || out.samples != VK_SAMPLE_COUNT_1_BIT || view.samples != VK_SAMPLE_COUNT_1_BIT) {
    return;  // (black sides)
  }
  const VulkanDevice::Functions& dfn = device_->functions();
  const VkDevice device = device_->device();
  if (sides_set_view_ != view.view) {
    VkDescriptorSetAllocateInfo alloc{VK_STRUCTURE_TYPE_DESCRIPTOR_SET_ALLOCATE_INFO};
    alloc.descriptorPool = sides_pool_;
    alloc.descriptorSetCount = 1;
    alloc.pSetLayouts = &sides_set_layout_;
    VkDescriptorSet set = VK_NULL_HANDLE;
    if (dfn.vkAllocateDescriptorSets(device, &alloc, &set) != VK_SUCCESS) return;
    const VkDescriptorImageInfo image_info{sides_sampler_, view.view, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL};
    VkWriteDescriptorSet write{VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET};
    write.dstSet = set;
    write.descriptorCount = 1;
    write.descriptorType = VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER;
    write.pImageInfo = &image_info;
    dfn.vkUpdateDescriptorSets(device, 1, &write, 0, nullptr);
    sides_set_ = set, sides_set_view_ = view.view;
  }
  // Framebuffer: the surface's colour alone (kept in framebuffers_ with no
  // second attachment, retired with the surface like its other ones).
  VkFramebuffer framebuffer = VK_NULL_HANDLE;
  for (Framebuffer& fb : framebuffers_) {
    if (fb.colour == out.image && fb.depth == VK_NULL_HANDLE) {
      fb.last_submission = recording_submission_;
      framebuffer = fb.framebuffer;
    }
  }
  if (!framebuffer) {
    VkFramebufferCreateInfo info{VK_STRUCTURE_TYPE_FRAMEBUFFER_CREATE_INFO};
    info.renderPass = sides_pass_;
    info.attachmentCount = 1;
    info.pAttachments = &out.view;
    info.width = out.width, info.height = out.height, info.layers = 1;
    if (dfn.vkCreateFramebuffer(device, &info, nullptr, &framebuffer) != VK_SUCCESS) return;
    framebuffers_.push_back({out.image, VK_NULL_HANDLE, framebuffer, recording_submission_});
  }
  Transition(view, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL, cmd);
  Transition(out, VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL, cmd);
  VkRenderPassBeginInfo begin{VK_STRUCTURE_TYPE_RENDER_PASS_BEGIN_INFO};
  begin.renderPass = sides_pass_;
  begin.framebuffer = framebuffer;
  begin.renderArea = {{0, 0}, {out.width, out.height}};
  dfn.vkCmdBeginRenderPass(cmd, &begin, VK_SUBPASS_CONTENTS_INLINE);
  dfn.vkCmdBindPipeline(cmd, VK_PIPELINE_BIND_POINT_GRAPHICS, sides_pipeline_);
  dfn.vkCmdBindDescriptorSets(cmd, VK_PIPELINE_BIND_POINT_GRAPHICS, sides_layout_, 0, 1, &sides_set_, 0, nullptr);
  const VkViewport viewport{0.0f, 0.0f, float(out.width), float(out.height), 0.0f, 1.0f};
  dfn.vkCmdSetViewport(cmd, 0, 1, &viewport);
  const SplitSidesParams params{float(out.width), row_top, row_height, view_left, view_right};
  dfn.vkCmdPushConstants(cmd, sides_layout_, VK_SHADER_STAGE_FRAGMENT_BIT, 0, sizeof(params), &params);
  const int32_t top = int32_t(row_top + 0.5f), height = int32_t(row_height + 0.5f);
  const int32_t sides[2][2] = {{0, int32_t(view_left + 0.5f)},
                               {int32_t(view_right + 0.5f), int32_t(out.width)}};
  for (const auto& side : sides) {
    if (side[1] <= side[0] || height <= 0) continue;
    const VkRect2D scissor{{side[0], top}, {uint32_t(side[1] - side[0]), uint32_t(height)}};
    dfn.vkCmdSetScissor(cmd, 0, 1, &scissor);
    dfn.vkCmdDraw(cmd, 3, 1, 0, 0);
  }
  dfn.vkCmdEndRenderPass(cmd);
}

VkSampleCountFlagBits RenderTargets::SamplesFor(uint8_t msaa) const {
  VkSampleCountFlagBits wanted = msaa >= 2   ? VK_SAMPLE_COUNT_4_BIT
                                 : msaa == 1 ? VK_SAMPLE_COUNT_2_BIT
                                             : VK_SAMPLE_COUNT_1_BIT;
  // The anti-aliasing setting (effects/post_effects.h), for the surfaces
  // the game multisamples: 0 off, 1 the game's own, 2 4x, 3 8x. A change
  // re-creates those surfaces at the next frame (EnsureSurface compares the
  // count): one frame starts from a cleared picture, the next is whole.
  if (msaa) {
    switch (REXCVAR_GET(anti_aliasing)) {
      case 0: wanted = VK_SAMPLE_COUNT_1_BIT; break;
      case 2: wanted = VK_SAMPLE_COUNT_4_BIT; break;
      case 3: wanted = VK_SAMPLE_COUNT_8_BIT; break;
      default: break;
    }
  }
  // What this GPU can't do steps down (8 -> 4 -> 2 -> 1).
  if (!(msaa_supported_ & wanted)) {
    ReportOnce(std::to_string(uint32_t(wanted)) + "x MSAA on this GPU (drawn with fewer samples)");
    while (wanted != VK_SAMPLE_COUNT_1_BIT && !(msaa_supported_ & wanted)) {
      wanted = VkSampleCountFlagBits(wanted >> 1);
    }
  }
  return wanted;
}

VkExtent2D RenderTargets::SurfaceExtent(uint32_t guest) const {
  auto it = surfaces_.find(guest);
  return it != surfaces_.end() && it->second.image ? VkExtent2D{it->second.width, it->second.height}
                                                    : VkExtent2D{0, 0};
}

VkSampleCountFlagBits RenderTargets::SurfaceSamples(uint32_t guest) const {
  auto it = surfaces_.find(guest);
  return it != surfaces_.end() && it->second.image ? it->second.samples : VK_SAMPLE_COUNT_1_BIT;
}

bool RenderTargets::CreateImage(Image& image, uint32_t width, uint32_t height, bool depth,
                                VkFormat format, VkSampleCountFlagBits samples) {
  const bool multisampled = samples != VK_SAMPLE_COUNT_1_BIT;
  VkImageCreateInfo info{VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO};
  info.imageType = VK_IMAGE_TYPE_2D;
  info.format = depth                             ? depth_format_
                : format != VK_FORMAT_UNDEFINED ? format
                                                  : colour_format_;
  info.extent = {width, height, 1};
  info.mipLevels = 1;
  info.arrayLayers = 1;
  info.samples = samples;
  info.tiling = VK_IMAGE_TILING_OPTIMAL;
  // Attachment, copied from (resolves), cleared/copied into, sampled. A
  // multisampled colour surface is resolved (a transfer), never sampled; a
  // multisampled depth surface is sampled by the depth copy shader, never
  // copied from.
  if (!multisampled) {
    info.usage = VK_IMAGE_USAGE_TRANSFER_SRC_BIT | VK_IMAGE_USAGE_TRANSFER_DST_BIT |
                 (depth ? VK_IMAGE_USAGE_DEPTH_STENCIL_ATTACHMENT_BIT | VK_IMAGE_USAGE_SAMPLED_BIT
                        : VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT | VK_IMAGE_USAGE_SAMPLED_BIT);
  } else if (depth) {
    info.usage = VK_IMAGE_USAGE_TRANSFER_DST_BIT | VK_IMAGE_USAGE_DEPTH_STENCIL_ATTACHMENT_BIT |
                 VK_IMAGE_USAGE_SAMPLED_BIT;
  } else {
    info.usage = VK_IMAGE_USAGE_TRANSFER_SRC_BIT | VK_IMAGE_USAGE_TRANSFER_DST_BIT |
                 VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT;
  }
  info.sharingMode = VK_SHARING_MODE_EXCLUSIVE;
  info.initialLayout = VK_IMAGE_LAYOUT_UNDEFINED;
  VmaAllocationCreateInfo alloc_info{};
  alloc_info.usage = VMA_MEMORY_USAGE_AUTO_PREFER_DEVICE;
  if (vmaCreateImage(allocator_, &info, &alloc_info, &image.image, &image.allocation, nullptr) !=
      VK_SUCCESS) {
    image = Image{};
    return false;
  }
  VkImageViewCreateInfo view_info{VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO};
  view_info.image = image.image;
  view_info.viewType = VK_IMAGE_VIEW_TYPE_2D;
  view_info.format = info.format;
  view_info.subresourceRange = {AspectOf(depth), 0, 1, 0, 1};
  if (device_->functions().vkCreateImageView(device_->device(), &view_info, nullptr,
                                             &image.view) != VK_SUCCESS) {
    DestroyImage(image);
    return false;
  }
  image.width = width;
  image.height = height;
  image.depth = depth;
  image.samples = samples;
  image.format = info.format;
  image.layout = VK_IMAGE_LAYOUT_UNDEFINED;
  // (Only a depth surface IN the depth format: the depth and stencil copies
  // are colour images made through here too.)
  if (depth && copy_set_layout_ && (multisampled || copy_pipeline_single_)) {
    // The depth copy shader reads each aspect through its own view, bound by
    // a descriptor set made once here (1x surfaces too: depth_copy_single).
    const auto& dfn = device_->functions();
    view_info.subresourceRange = {VK_IMAGE_ASPECT_DEPTH_BIT, 0, 1, 0, 1};
    VkResult result = dfn.vkCreateImageView(device_->device(), &view_info, nullptr,
                                            &image.depth_view);
    view_info.subresourceRange = {VK_IMAGE_ASPECT_STENCIL_BIT, 0, 1, 0, 1};
    if (result == VK_SUCCESS) {
      result = dfn.vkCreateImageView(device_->device(), &view_info, nullptr, &image.stencil_view);
    }
    VkDescriptorSetAllocateInfo alloc{VK_STRUCTURE_TYPE_DESCRIPTOR_SET_ALLOCATE_INFO};
    alloc.descriptorPool = copy_pool_;
    alloc.descriptorSetCount = 1;
    alloc.pSetLayouts = &copy_set_layout_;
    if (result == VK_SUCCESS) {
      result = dfn.vkAllocateDescriptorSets(device_->device(), &alloc, &image.copy_set);
    }
    if (result != VK_SUCCESS) {
      image.copy_set = VK_NULL_HANDLE;
      DestroyImage(image);
      return false;
    }
    // Sampled in SHADER_READ_ONLY_OPTIMAL (ResolveDepthMultisampled).
    const VkDescriptorImageInfo images[2] = {
        {copy_sampler_, image.depth_view, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL},
        {copy_sampler_, image.stencil_view, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL}};
    VkWriteDescriptorSet write{VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET};
    write.dstSet = image.copy_set;
    write.dstBinding = 0;
    write.descriptorCount = 2;
    write.descriptorType = VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER;
    write.pImageInfo = images;
    dfn.vkUpdateDescriptorSets(device_->device(), 1, &write, 0, nullptr);
  }
  return true;
}

void RenderTargets::DestroyImage(Image& image) {
  const auto& dfn = device_->functions();
  if (image.copy_set) {
    free_descriptor_sets_(device_->device(), copy_pool_, 1, &image.copy_set);
  }
  if (image.depth_view) dfn.vkDestroyImageView(device_->device(), image.depth_view, nullptr);
  if (image.stencil_view) dfn.vkDestroyImageView(device_->device(), image.stencil_view, nullptr);
  if (image.view) {
    dfn.vkDestroyImageView(device_->device(), image.view, nullptr);
  }
  if (image.image) {
    vmaDestroyImage(allocator_, image.image, image.allocation);
  }
  image = Image{};
}

void RenderTargets::BeginFrame(uint64_t completed) {
  completed_ = completed;
  ++frame_number_;
  const VulkanDevice::Functions& dfn = device_->functions();
  auto images_done = std::remove_if(image_graveyard_.begin(), image_graveyard_.end(),
                                    [&](Image& image) {
                                      if (image.last_submission > completed) return false;
                                      DestroyImage(image);
                                      return true;
                                    });
  image_graveyard_.erase(images_done, image_graveyard_.end());
  auto fbs_done = std::remove_if(framebuffer_graveyard_.begin(), framebuffer_graveyard_.end(),
                                 [&](Framebuffer& fb) {
                                   if (fb.last_submission > completed) return false;
                                   dfn.vkDestroyFramebuffer(device_->device(), fb.framebuffer,
                                                            nullptr);
                                   return true;
                                 });
  framebuffer_graveyard_.erase(fbs_done, framebuffer_graveyard_.end());
  auto buffers_done = std::remove_if(buffer_graveyard_.begin(), buffer_graveyard_.end(),
                                     [&](Buffer& b) {
                                       if (b.last_submission > completed) return false;
                                       vmaDestroyBuffer(allocator_, b.buffer, b.allocation);
                                       return true;
                                     });
  buffer_graveyard_.erase(buffers_done, buffer_graveyard_.end());
}

void RenderTargets::Transition(Image& image, VkImageLayout layout, VkCommandBuffer cmd) {
  const LayoutUse before = UseOf(image.layout), after = UseOf(layout);
  VkImageMemoryBarrier barrier{VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER};
  barrier.srcAccessMask = before.writes;
  barrier.dstAccessMask = after.access;
  barrier.oldLayout = image.layout;
  barrier.newLayout = layout;
  barrier.srcQueueFamilyIndex = barrier.dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
  barrier.image = image.image;
  barrier.subresourceRange = {AspectOf(image.depth), 0, 1, 0, 1};
  device_->functions().vkCmdPipelineBarrier(cmd, before.stages, after.stages, 0, 0, nullptr, 0,
                                            nullptr, 1, &barrier);
  image.layout = layout;
  image.last_submission = recording_submission_;
}

void RenderTargets::ClearNew(Image& image, VkCommandBuffer cmd) {
  const VulkanDevice::Functions& dfn = device_->functions();
  Transition(image, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, cmd);
  const VkImageSubresourceRange range{AspectOf(image.depth), 0, 1, 0, 1};
  if (image.depth) {
    // ("far_value", not "far": Windows' headers define near / far as macros)
    const VkClearDepthStencilValue far_value{0.0f, 0};  // reversed depth: 0 = far
    cmd_clear_depth_stencil_image_(cmd, image.image, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, &far_value,
                                    1, &range);
  } else {
    const VkClearColorValue black{{0.0f, 0.0f, 0.0f, 1.0f}};
    dfn.vkCmdClearColorImage(cmd, image.image, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, &black, 1,
                             &range);
  }
}

// Retires an image (and the framebuffers made with it) once the GPU is done.
#define RETIRE(image_ref)                                                             \
  do {                                                                                \
    for (auto it = framebuffers_.begin(); it != framebuffers_.end();) {               \
      if (it->colour == (image_ref).image || it->depth == (image_ref).image) {        \
        framebuffer_graveyard_.push_back(*it);                                        \
        it = framebuffers_.erase(it);                                                 \
      } else {                                                                        \
        ++it;                                                                         \
      }                                                                               \
    }                                                                                 \
    image_graveyard_.push_back(image_ref);                                            \
    (image_ref) = Image{};                                                            \
  } while (0)

RenderTargets::Image* RenderTargets::EnsureSurface(const Surface& surface, VkCommandBuffer cmd) {
  if (!surface.guest || !surface.width || !surface.height || surface.width > 8192 ||
      surface.height > 8192) {
    return nullptr;
  }
  if (!surface.depth && surface.format > 1) {
    // Only 8-bit RGBA (format 0, and 1 = the same with gamma) so far.
    ReportOnce("colour surface format " + std::to_string(surface.format) + " (drawn as RGBA8)");
  }
  // Once per colour format: which ones the game draws into (findings/44
  // s.5: so far only format 0, 8-bit RGBA).
  if (!surface.depth) {
    static uint32_t formats_seen = 0;
    if (!(formats_seen & (1u << (surface.format & 31)))) {
      formats_seen |= 1u << (surface.format & 31);
      REXLOG_INFO("NativeRenderer: colour surface format {} first seen ({}x{}, msaa {}, at {:08X})",
                  surface.format, surface.width, surface.height, surface.msaa, surface.guest);
    }
  }
  const VkSampleCountFlagBits samples = SamplesFor(surface.msaa);
  // Our image is the surface at the render scale (RENDER SCALE).
  const uint32_t width = uint32_t(ScaledX(int32_t(surface.width)));
  const uint32_t height = uint32_t(ScaledY(int32_t(surface.height)));
  Image& image = surfaces_[surface.guest];
  if (image.image && image.width == width && image.height == height &&
      image.depth == surface.depth && image.samples == samples) {
    return &image;
  }
  if (image.image) {
    RETIRE(image);
  }
  if (!CreateImage(image, width, height, surface.depth, VK_FORMAT_UNDEFINED, samples)) {
    REXLOG_ERROR("NativeRenderer: can't create a {}x{} {}x MSAA surface image", width, height,
                 uint32_t(samples));
    surfaces_.erase(surface.guest);
    return nullptr;
  }
  REXLOG_DEBUG("NativeRenderer: surface {:08X}: {}x{} {} {}x MSAA", surface.guest, width,
               height, surface.depth ? "depth" : "colour",
               uint32_t(samples));
  ClearNew(image, cmd);
  return &image;
}

RenderTargets::Image* RenderTargets::EnsureColourImage(std::unordered_map<uint32_t, Image>& map,
                                                       uint32_t key, uint32_t width,
                                                       uint32_t height, VkFormat format,
                                                       VkCommandBuffer cmd) {
  if (!key) {
    return nullptr;
  }
  Image& image = map[key];
  if (image.image && image.width == width && image.height == height && image.format == format) {
    return &image;
  }
  if (image.image) {
    RETIRE(image);
  }
  if (!CreateImage(image, width, height, false, format)) {
    map.erase(key);
    return nullptr;
  }
  REXLOG_DEBUG("NativeRenderer: resolve texture {:08X}: {}x{} (format {})", key, width, height,
               uint32_t(format));
  ClearNew(image, cmd);
  Transition(image, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL, cmd);
  return &image;
}

RenderTargets::Image* RenderTargets::EnsureTexture(const GuestTexture& texture,
                                                   VkCommandBuffer cmd) {
  uint32_t width, height;
  TextureSize(texture, width, height);
  width = uint32_t(ScaledX(int32_t(width)));  // at the render scale
  height = uint32_t(ScaledY(int32_t(height)));
  return EnsureColourImage(textures_, TextureKey(texture), width, height, colour_format_, cmd);
}

bool RenderTargets::EnsureDepthCopies(const GuestTexture& texture, VkCommandBuffer cmd) {
  uint32_t width, height;
  TextureSize(texture, width, height);
  width = uint32_t(ScaledX(int32_t(width)));  // at the render scale
  height = uint32_t(ScaledY(int32_t(height)));
  const uint32_t key = TextureKey(texture);
  return EnsureColourImage(depth_copies_, key, width, height, VK_FORMAT_R32_SFLOAT, cmd) &&
         EnsureColourImage(stencil_copies_, key, width, height, VK_FORMAT_R8_UNORM, cmd);
}

bool RenderTargets::EnsureStaging(VkDeviceSize size) {
  if (staging_.buffer && staging_.size >= size) {
    return true;
  }
  if (staging_.buffer) {
    buffer_graveyard_.push_back(staging_);
    staging_ = Buffer{};
  }
  VkBufferCreateInfo info{VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO};
  info.size = std::max<VkDeviceSize>(size, 1280 * 720 * 4);  // one 720p depth copy at least
  info.usage = VK_BUFFER_USAGE_TRANSFER_SRC_BIT | VK_BUFFER_USAGE_TRANSFER_DST_BIT;
  info.sharingMode = VK_SHARING_MODE_EXCLUSIVE;
  VmaAllocationCreateInfo alloc_info{};
  alloc_info.usage = VMA_MEMORY_USAGE_AUTO_PREFER_DEVICE;
  if (vmaCreateBuffer(allocator_, &info, &alloc_info, &staging_.buffer, &staging_.allocation,
                      nullptr) != VK_SUCCESS) {
    staging_ = Buffer{};
    return false;
  }
  staging_.size = info.size;
  return true;
}

RenderTargets::Image* RenderTargets::ScratchDepth(uint32_t width, uint32_t height,
                                                  VkSampleCountFlagBits samples,
                                                  VkCommandBuffer cmd) {
  Image& scratch = scratch_depth_[SampleIndex(samples)];
  if (scratch.image && scratch.width >= width && scratch.height >= height) {
    return &scratch;
  }
  width = std::max(width, scratch.width);
  height = std::max(height, scratch.height);
  if (scratch.image) {
    RETIRE(scratch);
  }
  if (!CreateImage(scratch, width, height, true, VK_FORMAT_UNDEFINED, samples)) {
    return nullptr;
  }
  ClearNew(scratch, cmd);
  return &scratch;
}

// LOW-RES PARTICLES (particle_resolution; NativeRenderer::RecordPasses
// "PARTICLE LAYER"): the layer a run of sprites is drawn into, `width` x
// `height` (the surface's size / 2 or / 4), 1x, the surfaces' colour format,
// cleared to (0, 0, 0, 1) = "no light added, all of the scene shows".
// Drawn with the ordinary 1x render pass and the 1x scratch depth (the layer
// pipelines don't test depth: a soft sprite's own depth fade hides it behind
// the scene).
bool RenderTargets::BeginLayerPass(uint32_t width, uint32_t height, const VkRect2D& part, VkCommandBuffer cmd) {
  EndPass(cmd);
  if (layer_.image && (layer_.width != width || layer_.height != height)) {
    RETIRE(layer_);
  }
  if (!layer_.image) {
    if (!CreateImage(layer_, width, height, false, colour_format_, VK_SAMPLE_COUNT_1_BIT)) {
      return false;
    }
    REXLOG_INFO("NativeRenderer: particle layer {}x{} (particle_resolution)", width, height);
  }
  Image* depth = ScratchDepth(width, height, VK_SAMPLE_COUNT_1_BIT, cmd);
  if (!depth) return false;
  Transition(layer_, VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL, cmd);
  Transition(*depth, VK_IMAGE_LAYOUT_DEPTH_STENCIL_ATTACHMENT_OPTIMAL, cmd);
  const VkRenderPass pass = render_pass(VK_SAMPLE_COUNT_1_BIT);
  const VkFramebuffer framebuffer = GetFramebuffer(layer_, *depth, pass);
  if (!framebuffer) return false;
  VkRenderPassBeginInfo begin{VK_STRUCTURE_TYPE_RENDER_PASS_BEGIN_INFO};
  begin.renderPass = pass;
  begin.framebuffer = framebuffer;
  begin.renderArea = {{0, 0}, {width, height}};
  const VulkanDevice::Functions& dfn = device_->functions();
  dfn.vkCmdBeginRenderPass(cmd, &begin, VK_SUBPASS_CONTENTS_INLINE);
  VkClearAttachment clear{};
  clear.aspectMask = VK_IMAGE_ASPECT_COLOR_BIT;
  clear.colorAttachment = 0;
  clear.clearValue.color = {{0.0f, 0.0f, 0.0f, 1.0f}};
  // Only the run's part (`part`, with a margin the composite's filtering
  // never reads past) is cleared and used.
  const VkClearRect rect{part, 0, 1};
  dfn.vkCmdClearAttachments(cmd, 1, &clear, 1, &rect);
  pass_colour_ = &layer_;
  pass_depth_ = depth;
  pass_targets_ = Targets{};  // (BeginPass opens a surface's pass again)
  pass_extent_ = {width, height};
  return true;
}

// The depth surface `depth_surface` as it is NOW, shrunk to the layer's
// size: pixel n = the source's sample 0 at n x div + div / 2 (R32F, the
// depth copy pass with its shrink). The layer's sprites test against it
// (particle.frag, layer depth) the way the full-size ones test against the
// depth surface. Recorded outside any pass; null = can't (no copy pipeline
// for this surface: the run is then drawn at full size).
VkImageView RenderTargets::LayerDepth(uint32_t depth_surface, uint32_t width, uint32_t height, int div,
                                      const VkRect2D& part, VkCommandBuffer cmd) {
  EndPass(cmd);
  auto it = surfaces_.find(depth_surface);
  if (it == surfaces_.end() || !it->second.image || !it->second.depth || !it->second.copy_set) return VK_NULL_HANDLE;
  Image& src = it->second;
  const bool single = src.samples == VK_SAMPLE_COUNT_1_BIT;
  if (single ? !copy_pipeline_single_ : !copy_pipeline_) return VK_NULL_HANDLE;
  for (Image* image : {&layer_depth_, &layer_stencil_}) {
    if (image->image && (image->width != width || image->height != height)) {
      RETIRE(*image);
    }
    if (!image->image &&
        !CreateImage(*image, width, height, false,
                     image == &layer_depth_ ? VK_FORMAT_R32_SFLOAT : VK_FORMAT_R8_UNORM, VK_SAMPLE_COUNT_1_BIT)) {
      return VK_NULL_HANDLE;
    }
  }
  const VulkanDevice::Functions& dfn = device_->functions();
  Transition(src, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL, cmd);
  Transition(layer_depth_, VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL, cmd);
  Transition(layer_stencil_, VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL, cmd);
  const VkFramebuffer framebuffer = GetFramebuffer(layer_depth_, layer_stencil_, copy_pass_);
  if (!framebuffer) return VK_NULL_HANDLE;
  const VkRect2D area = part;  // only the run's part of the layer
  VkRenderPassBeginInfo begin{VK_STRUCTURE_TYPE_RENDER_PASS_BEGIN_INFO};
  begin.renderPass = copy_pass_;
  begin.framebuffer = framebuffer;
  begin.renderArea = area;
  dfn.vkCmdBeginRenderPass(cmd, &begin, VK_SUBPASS_CONTENTS_INLINE);
  dfn.vkCmdBindPipeline(cmd, VK_PIPELINE_BIND_POINT_GRAPHICS, single ? copy_pipeline_single_ : copy_pipeline_);
  const VkViewport viewport{0.0f, 0.0f, float(width), float(height), 0.0f, 1.0f};
  dfn.vkCmdSetViewport(cmd, 0, 1, &viewport);
  dfn.vkCmdSetScissor(cmd, 0, 1, &area);
  dfn.vkCmdBindDescriptorSets(cmd, VK_PIPELINE_BIND_POINT_GRAPHICS, copy_layout_, 0, 1, &src.copy_set, 0, nullptr);
  const DepthCopyParams params{div / 2, div / 2, single ? 0 : VulkanSampleOf(0, src.samples), div};
  dfn.vkCmdPushConstants(cmd, copy_layout_, VK_SHADER_STAGE_FRAGMENT_BIT, 0, sizeof(params), &params);
  dfn.vkCmdDraw(cmd, 3, 1, 0, 0);
  dfn.vkCmdEndRenderPass(cmd);
  Transition(layer_depth_, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL, cmd);
  Transition(layer_stencil_, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL, cmd);
  return layer_depth_.view;
}

VkImageView RenderTargets::FinishLayer(VkCommandBuffer cmd) {
  EndPass(cmd);
  if (!layer_.image) return VK_NULL_HANDLE;
  Transition(layer_, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL, cmd);
  return layer_.view;
}

#undef RETIRE

void RenderTargets::Prepare(const Frame& frame, VkCommandBuffer cmd, uint64_t submission) {
  recording_submission_ = submission;
  for (const Surface& surface : frame.surfaces) {
    EnsureSurface(surface, cmd);
  }
  for (const ResolveCommand& resolve : frame.resolves) {
    if (resolve.depth) {
      EnsureDepthCopies(resolve.dest, cmd);
    } else {
      EnsureTexture(resolve.dest, cmd);
    }
  }
}

RenderTargets::TextureView RenderTargets::FindTexture(const GuestTexture& texture) const {
  const uint32_t format = TextureFormatOf(texture);
  const auto& map =
      format == kFormat24_8 || format == kFormat24_8Float ? depth_copies_ : textures_;
  auto it = map.find(TextureKey(texture));
  if (it == map.end() || !it->second.image) {
    return {};
  }
  it->second.read_frame = frame_number_;  // (copy census)
  return {it->second.view, it->second.width, it->second.height};
}

RenderTargets::ResolveTarget RenderTargets::TargetOf(const ResolveCommand& r) const {
  ResolveTarget t;
  const uint32_t key = TextureKey(r.dest);
  const Image* image = nullptr;
  const Image* stencil = nullptr;
  if (r.depth) {
    auto d = depth_copies_.find(key);
    auto st = stencil_copies_.find(key);
    if (d == depth_copies_.end() || st == stencil_copies_.end()) return t;
    image = &d->second;
    stencil = &st->second;
  } else {
    auto it = textures_.find(key);
    if (it == textures_.end()) return t;
    image = &it->second;
  }
  if (!image->image) return t;
  t.view = image->view;
  if (stencil && stencil->image) t.stencil_view = stencil->view;
  uint64_t read = image->read_frame;
  if (stencil) read = std::max(read, stencil->read_frame);
  t.read_lately = read != 0 && read + kUnreadFrames >= frame_number_;
  // Whole = the rectangle, scaled like Resolve scales it, starts at the
  // image's corner and reaches its far edges.
  t.whole = ScaledX(r.dest_x) <= 0 && ScaledY(r.dest_y) <= 0 &&
            ScaledX(r.x1) - ScaledX(r.x0) >= int32_t(image->width) &&
            ScaledY(r.y1) - ScaledY(r.y0) >= int32_t(image->height);
  return t;
}

RenderTargets::TextureView RenderTargets::FindStencilCopy(const GuestTexture& texture) const {
  auto it = stencil_copies_.find(TextureKey(texture));
  if (it == stencil_copies_.end() || !it->second.image) {
    return {};
  }
  it->second.read_frame = frame_number_;  // (copy census)
  return {it->second.view, it->second.width, it->second.height};
}

VkFramebuffer RenderTargets::GetFramebuffer(Image& first, Image& second, VkRenderPass pass) {
  for (Framebuffer& fb : framebuffers_) {
    if (fb.colour == first.image && fb.depth == second.image) {
      fb.last_submission = recording_submission_;
      return fb.framebuffer;
    }
  }
  const VkImageView views[2] = {first.view, second.view};
  VkFramebufferCreateInfo info{VK_STRUCTURE_TYPE_FRAMEBUFFER_CREATE_INFO};
  info.renderPass = pass;
  info.attachmentCount = 2;
  info.pAttachments = views;
  info.width = first.width;
  info.height = first.height;
  info.layers = 1;
  VkFramebuffer framebuffer = VK_NULL_HANDLE;
  if (device_->functions().vkCreateFramebuffer(device_->device(), &info, nullptr,
                                               &framebuffer) != VK_SUCCESS) {
    return VK_NULL_HANDLE;
  }
  framebuffers_.push_back({first.image, second.image, framebuffer, recording_submission_});
  return framebuffer;
}

bool RenderTargets::BeginPass(const Targets& targets, VkCommandBuffer cmd, bool& has_depth) {
  if (pass_colour_ && targets == pass_targets_) {
    has_depth = !IsScratch(pass_depth_);
    return true;
  }
  EndPass(cmd);
  auto colour_it = surfaces_.find(targets.colour);
  if (!targets.colour || colour_it == surfaces_.end() || !colour_it->second.image) {
    return false;
  }
  Image& colour = colour_it->second;
  // The game's depth surface, if it has one that covers the colour surface
  // with the same number of samples (Vulkan wants both attachments alike);
  // otherwise the scratch image (draws then don't test depth).
  Image* depth = nullptr;
  auto depth_it = surfaces_.find(targets.depth);
  if (targets.depth && depth_it != surfaces_.end() && depth_it->second.image &&
      depth_it->second.width >= colour.width && depth_it->second.height >= colour.height &&
      depth_it->second.samples == colour.samples) {
    depth = &depth_it->second;
  } else {
    if (targets.depth) {
      ReportOnce("a depth surface smaller than its colour surface, or with other MSAA");
    }
    depth = ScratchDepth(colour.width, colour.height, colour.samples, cmd);
  }
  if (!depth) {
    return false;
  }
  has_depth = !IsScratch(depth);
  Transition(colour, VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL, cmd);
  Transition(*depth, VK_IMAGE_LAYOUT_DEPTH_STENCIL_ATTACHMENT_OPTIMAL, cmd);
  const VkRenderPass pass = render_pass(colour.samples);
  const VkFramebuffer framebuffer = GetFramebuffer(colour, *depth, pass);
  if (!framebuffer) {
    return false;
  }
  VkRenderPassBeginInfo begin{VK_STRUCTURE_TYPE_RENDER_PASS_BEGIN_INFO};
  begin.renderPass = pass;
  begin.framebuffer = framebuffer;
  begin.renderArea = {{0, 0}, {colour.width, colour.height}};
  device_->functions().vkCmdBeginRenderPass(cmd, &begin, VK_SUBPASS_CONTENTS_INLINE);
  pass_colour_ = &colour;
  pass_depth_ = depth;
  pass_targets_ = targets;
  pass_extent_ = {colour.width, colour.height};
  return true;
}

void RenderTargets::EndPass(VkCommandBuffer cmd) {
  if (!pass_colour_) {
    return;
  }
  device_->functions().vkCmdEndRenderPass(cmd);
  pass_colour_ = pass_depth_ = nullptr;
}

void RenderTargets::Resolve(const ResolveCommand& r, VkCommandBuffer cmd) {
  EndPass(cmd);
  if (r.depth) {
    ResolveDepth(r, cmd);
    return;
  }
  auto src_it = surfaces_.find(r.source);
  auto dst_it = textures_.find(TextureKey(r.dest));
  if (src_it == surfaces_.end() || dst_it == textures_.end() || !src_it->second.image ||
      !dst_it->second.image) {
    return;
  }
  Image& src = src_it->second;
  Image& dst = dst_it->second;
  ++census_.colour;
  if (!r.frontbuffer && dst.read_frame + kUnreadFrames < frame_number_) ++census_.colour_unread;
  // Clamp the rectangle to both images.
  // (The game's rectangle in its pixels, at the render scale: each edge
  // scaled alone so neighbouring strips still meet.)
  const int32_t x0 = std::clamp(ScaledX(r.x0), 0, int32_t(src.width));
  const int32_t y0 = std::clamp(ScaledY(r.y0), 0, int32_t(src.height));
  const int32_t x1 = std::clamp(ScaledX(r.x1), x0, int32_t(src.width));
  const int32_t y1 = std::clamp(ScaledY(r.y1), y0, int32_t(src.height));
  const int32_t dx = std::clamp(ScaledX(r.dest_x), 0, int32_t(dst.width));
  const int32_t dy = std::clamp(ScaledY(r.dest_y), 0, int32_t(dst.height));
  const int32_t w = std::min(x1 - x0, int32_t(dst.width) - dx);
  const int32_t h = std::min(y1 - y0, int32_t(dst.height) - dy);
  if (w <= 0 || h <= 0) {
    return;
  }
  Transition(src, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, cmd);
  Transition(dst, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, cmd);
  if (src.samples != VK_SAMPLE_COUNT_1_BIT) {
    // A multisampled surface: each pixel becomes the average of its samples,
    // what D3D asks the GPU for when the game names no sample (its resolve
    // picks "all fragments" for a 2x surface; findings/16). A resolve of one
    // chosen sample (never seen) is averaged too, and reported.
    if (r.sample_select >= 1 && r.sample_select <= 4) {
      ReportOnce("a colour resolve of one sample of an MSAA surface (averaged instead)");
    }
    VkImageResolve region{};
    region.srcSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1};
    region.srcOffset = {x0, y0, 0};
    region.dstSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1};
    region.dstOffset = {dx, dy, 0};
    region.extent = {uint32_t(w), uint32_t(h), 1};
    cmd_resolve_image_(cmd, src.image, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, dst.image,
                       VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, 1, &region);
  } else {
    VkImageCopy region{};
    region.srcSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1};
    region.srcOffset = {x0, y0, 0};
    region.dstSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1};
    region.dstOffset = {dx, dy, 0};
    region.extent = {uint32_t(w), uint32_t(h), 1};
    cmd_copy_image_(cmd, src.image, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, dst.image,
                    VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, 1, &region);
  }
  Transition(dst, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL, cmd);
}

// -----------------------------------------------------------------------------
// SPLIT SCREEN (players/split_screen.cpp drew the world once per player; the
// recorder marked where each view ended: frame.h ViewCommand)
// -----------------------------------------------------------------------------

RenderTargets::Image* RenderTargets::EnsureView(int i, const Image& like, VkCommandBuffer cmd) {
  Image& image = views_[i];
  if (image.image && image.width == like.width && image.height == like.height &&
      image.format == like.format && image.samples == like.samples) {
    return &image;
  }
  if (image.image) {
    // Retired like RETIRE does (that macro ends before this part of the file):
    // its framebuffers and the image wait until the GPU is done with them.
    for (auto it = framebuffers_.begin(); it != framebuffers_.end();) {
      if (it->colour == image.image || it->depth == image.image) {
        framebuffer_graveyard_.push_back(*it);
        it = framebuffers_.erase(it);
      } else {
        ++it;
      }
    }
    image_graveyard_.push_back(image);
    image = Image{};
  }
  if (!CreateImage(image, like.width, like.height, false, like.format, like.samples)) {
    return nullptr;
  }
  REXLOG_INFO("Split screen: view picture {} is {}x{} ({} samples)", i, like.width, like.height,
              uint32_t(like.samples));
  ClearNew(image, cmd);
  return &image;
}

void RenderTargets::SaveView(uint32_t surface, int view, VkCommandBuffer cmd) {
  EndPass(cmd);
  auto it = surfaces_.find(surface);
  if (view < 0 || view > 2 || it == surfaces_.end() || !it->second.image || it->second.depth) {
    return;
  }
  Image& src = it->second;
  Image* dst = EnsureView(view, src, cmd);
  if (!dst) {
    return;
  }
  Transition(src, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, cmd);
  Transition(*dst, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, cmd);
  VkImageCopy region{};
  region.srcSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1};
  region.dstSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1};
  region.extent = {src.width, src.height, 1};
  cmd_copy_image_(cmd, src.image, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, dst->image,
                  VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, 1, &region);
}

void RenderTargets::ComposeViews(uint32_t surface, int count, const split_screen::Layout& layout,
                                 VkCommandBuffer cmd) {
  EndPass(cmd);
  auto it = surfaces_.find(surface);
  if (count < 2 || count > 4 || it == surfaces_.end() || !it->second.image ||
      it->second.depth) {
    return;
  }
  Image& out = it->second;
  const int last = count - 1;
  // Every saved view must be there, the same shape as the surface (a view
  // that drew elsewhere: show the last view alone rather than garbage).
  for (int v = 0; v < last; ++v) {
    const Image& saved = views_[v];
    if (!saved.image || saved.width != out.width || saved.height != out.height ||
        saved.format != out.format || saved.samples != out.samples) {
      return;
    }
  }
  // A quarter is a filtered shrink (blit), which can't read a multisampled
  // image; the crops (halves, bands) are plain copies, fine with any samples
  // (copied as they are; the game's own resolve averages them later).
  bool any_quarter = false;
  for (int v = 0; v <= last; ++v) {
    any_quarter |= split_screen::ViewShape(count, v, layout) == split_screen::Shape::kQuarter;
  }
  if (any_quarter && (out.samples != VK_SAMPLE_COUNT_1_BIT || !cmd_blit_image_)) {
    static bool told = false;
    if (!told) {
      told = true;
      REXLOG_WARN("Split screen: quarters need a 1x surface; this one is multisampled");
    }
    return;
  }
  // The last view: copied out first (the surface becomes the canvas).
  Image* copy = EnsureView(last, out, cmd);
  if (!copy) {
    return;
  }
  Transition(out, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, cmd);
  Transition(*copy, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, cmd);
  VkImageCopy whole{};
  whole.srcSubresource = whole.dstSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1};
  whole.extent = {out.width, out.height, 1};
  cmd_copy_image_(cmd, out.image, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, copy->image,
                  VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, 1, &whole);
  for (int v = 0; v <= last; ++v) {
    Transition(views_[v], VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, cmd);
  }
  Transition(out, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, cmd);
  const int32_t w = int32_t(out.width), h = int32_t(out.height);
  if (count > 2) {
    // Black under everything (parts no view covers).
    const VkClearColorValue black{{0.0f, 0.0f, 0.0f, 1.0f}};
    const VkImageSubresourceRange range{VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1};
    device_->functions().vkCmdClearColorImage(cmd, out.image, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL,
                                              &black, 1, &range);
  }
  for (int v = 0; v <= last; ++v) {
    float x0, y0, x1, y1;
    if (!split_screen::ViewArea(count, v, layout, x0, y0, x1, y1)) continue;
    const int32_t qx = int32_t(x0 * float(w) + 0.5f), qy = int32_t(y0 * float(h) + 0.5f);
    switch (split_screen::ViewShape(count, v, layout)) {
      case split_screen::Shape::kSideHalf:
      case split_screen::Shape::kBand: {
        // The middle half of the picture's width (x w/4 .. 3w/4, full
        // height) or of its height (y h/4 .. 3h/4, full width).
        const bool band = split_screen::ViewShape(count, v, layout) == split_screen::Shape::kBand;
        VkImageCopy half{};
        half.srcSubresource = half.dstSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1};
        half.srcOffset = band ? VkOffset3D{0, h / 4, 0} : VkOffset3D{w / 4, 0, 0};
        half.dstOffset = {qx, qy, 0};
        half.extent = band ? VkExtent3D{uint32_t(w), uint32_t(h / 2), 1} : VkExtent3D{uint32_t(w / 2), uint32_t(h), 1};
        cmd_copy_image_(cmd, views_[v].image, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, out.image,
                        VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, 1, &half);
        break;
      }
      case split_screen::Shape::kQuarter: {
        // The whole picture at half size (blit = filtered shrink).
        VkImageBlit blit{};
        blit.srcSubresource = blit.dstSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1};
        blit.srcOffsets[1] = {w, h, 1};
        blit.dstOffsets[0] = {qx, qy, 0};
        blit.dstOffsets[1] = {qx + w / 2, qy + h / 2, 1};
        cmd_blit_image_(cmd, views_[v].image, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, out.image,
                        VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, 1, &blit, VK_FILTER_LINEAR);
        break;
      }
    }
  }
  // Three players, "Blurred Sides": beside the lone view, that view blurred
  // (split_sides.frag), drawn now, before the game's HUD and menus.
  if (count == 3 && layout.three == split_screen::kThreeBlurred) {
    float x0, y0, x1, y1;
    if (split_screen::ViewArea(count, 2, layout, x0, y0, x1, y1)) {
      DrawBlurredSides(out, views_[2], y0 * float(h), (y1 - y0) * float(h), x0 * float(w), x1 * float(w), cmd);
    }
  }
}

bool RenderTargets::CopyToImage(const GuestTexture& resolved, VkImage dest,
                                VkImageLayout dest_layout, uint32_t width, uint32_t height,
                                VkCommandBuffer cmd) {
  EndPass(cmd);
  auto it = textures_.find(TextureKey(resolved));
  if (!resolved.present() || it == textures_.end() || !it->second.image) {
    return false;
  }
  Image& src = it->second;
  Transition(src, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, cmd);
  // `dest` isn't one of ours: its barriers by hand.
  Image dst;
  dst.image = dest;
  dst.layout = dest_layout;
  Transition(dst, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, cmd);
  VkImageCopy region{};
  region.srcSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1};
  region.dstSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1};
  region.extent = {std::min(width, src.width), std::min(height, src.height), 1};
  cmd_copy_image_(cmd, src.image, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, dest,
                                      VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, 1, &region);
  Transition(dst, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL, cmd);
  return true;
}

// A depth/stencil resolve: the rectangle of the depth surface, depth and
// stencil separately, into the destination's two copies (see the header).
// Each aspect: image -> staging buffer -> colour image, with barriers so the
// staging buffer's uses never overlap (earlier frames' included: a barrier
// covers everything submitted before it).
void RenderTargets::ResolveDepth(const ResolveCommand& r, VkCommandBuffer cmd) {
  const uint32_t key = TextureKey(r.dest);
  auto src_it = surfaces_.find(r.source);
  auto depth_it = depth_copies_.find(key);
  auto stencil_it = stencil_copies_.find(key);
  if (src_it == surfaces_.end() || depth_it == depth_copies_.end() ||
      stencil_it == stencil_copies_.end() || !src_it->second.image || !src_it->second.depth ||
      !depth_it->second.image || !stencil_it->second.image) {
    return;
  }
  Image& src = src_it->second;
  ++census_.depth;
  if (depth_it->second.read_frame + kUnreadFrames < frame_number_) ++census_.depth_unread;
  if (stencil_it->second.read_frame + kUnreadFrames < frame_number_) ++census_.stencil_unread;
  // Clamp the rectangle to both images (the copies share one size).
  const Image& dst_size = stencil_it->second;
  // (The game's rectangle in its pixels, at the render scale: each edge
  // scaled alone so neighbouring strips still meet.)
  const int32_t x0 = std::clamp(ScaledX(r.x0), 0, int32_t(src.width));
  const int32_t y0 = std::clamp(ScaledY(r.y0), 0, int32_t(src.height));
  const int32_t x1 = std::clamp(ScaledX(r.x1), x0, int32_t(src.width));
  const int32_t y1 = std::clamp(ScaledY(r.y1), y0, int32_t(src.height));
  const int32_t dx = std::clamp(ScaledX(r.dest_x), 0, int32_t(dst_size.width));
  const int32_t dy = std::clamp(ScaledY(r.dest_y), 0, int32_t(dst_size.height));
  const int32_t w = std::min(x1 - x0, int32_t(dst_size.width) - dx);
  const int32_t h = std::min(y1 - y0, int32_t(dst_size.height) - dy);
  if (w <= 0 || h <= 0) {
    return;
  }
  // By shader when we can (multisampled: the only way; 1x: much lighter than
  // the copy engine route below, which stays as the fallback).
  if (src.samples != VK_SAMPLE_COUNT_1_BIT || (src.copy_set && copy_pipeline_single_)) {
    ResolveRect rect{x0, y0, dx, dy, w, h};
    ResolveDepthMultisampled(r, rect, src, depth_it->second, stencil_it->second, cmd);
    return;
  }
  if (!EnsureStaging(VkDeviceSize(w) * h * 4)) {
    return;
  }
  const VulkanDevice::Functions& dfn = device_->functions();
  Transition(src, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, cmd);
  auto buffer_barrier = [&](VkAccessFlags src_access, VkAccessFlags dst_access) {
    VkBufferMemoryBarrier barrier{VK_STRUCTURE_TYPE_BUFFER_MEMORY_BARRIER};
    barrier.srcAccessMask = src_access;
    barrier.dstAccessMask = dst_access;
    barrier.srcQueueFamilyIndex = barrier.dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
    barrier.buffer = staging_.buffer;
    barrier.size = VK_WHOLE_SIZE;
    dfn.vkCmdPipelineBarrier(cmd, VK_PIPELINE_STAGE_TRANSFER_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT,
                             0, 0, nullptr, 1, &barrier, 0, nullptr);
  };
  auto copy_aspect = [&](VkImageAspectFlags aspect, Image& dst) {
    // The staging buffer's previous contents have been copied out.
    buffer_barrier(VK_ACCESS_TRANSFER_READ_BIT, VK_ACCESS_TRANSFER_WRITE_BIT);
    VkBufferImageCopy region{};
    region.bufferRowLength = uint32_t(w);
    region.bufferImageHeight = uint32_t(h);
    region.imageSubresource = {aspect, 0, 0, 1};
    region.imageOffset = {x0, y0, 0};
    region.imageExtent = {uint32_t(w), uint32_t(h), 1};
    dfn.vkCmdCopyImageToBuffer(cmd, src.image, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL,
                               staging_.buffer, 1, &region);
    buffer_barrier(VK_ACCESS_TRANSFER_WRITE_BIT, VK_ACCESS_TRANSFER_READ_BIT);
    Transition(dst, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, cmd);
    region.imageSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1};
    region.imageOffset = {dx, dy, 0};
    dfn.vkCmdCopyBufferToImage(cmd, staging_.buffer, dst.image,
                               VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, 1, &region);
    Transition(dst, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL, cmd);
  };
  // The depth aspect copies out as 32-bit floats only from a float depth
  // format (D24's would be packed integers).
  if (depth_format_ == VK_FORMAT_D32_SFLOAT_S8_UINT) {
    copy_aspect(VK_IMAGE_ASPECT_DEPTH_BIT, depth_it->second);
  } else {
    ReportOnce("depth copies with a 24-bit depth buffer");
  }
  copy_aspect(VK_IMAGE_ASPECT_STENCIL_BIT, stencil_it->second);
  staging_.last_submission = recording_submission_;
}

// A depth/stencil resolve of a MULTISAMPLED surface: Vulkan can't copy such
// an image to a buffer, and the game wants one sample (a depth can't be
// averaged), so a full-screen triangle (shaders/depth_copy.*) reads that
// sample of each pixel of the rectangle and writes the depth and stencil
// copies as two colour attachments.
void RenderTargets::ResolveDepthMultisampled(const ResolveCommand& r, const ResolveRect& rect,
                                             Image& src, Image& depth_copy,
                                             Image& stencil_copy, VkCommandBuffer cmd) {
  if (!src.copy_set) {
    return;
  }
  const VulkanDevice::Functions& dfn = device_->functions();
  Transition(src, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL, cmd);
  Transition(depth_copy, VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL, cmd);
  Transition(stencil_copy, VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL, cmd);
  const VkFramebuffer framebuffer = GetFramebuffer(depth_copy, stencil_copy, copy_pass_);
  if (!framebuffer) {
    return;
  }
  // Only the rectangle is drawn (and, loaded, the rest keeps its contents).
  const VkRect2D area{{rect.dx, rect.dy}, {uint32_t(rect.w), uint32_t(rect.h)}};
  VkRenderPassBeginInfo begin{VK_STRUCTURE_TYPE_RENDER_PASS_BEGIN_INFO};
  begin.renderPass = copy_pass_;
  begin.framebuffer = framebuffer;
  begin.renderArea = area;
  dfn.vkCmdBeginRenderPass(cmd, &begin, VK_SUBPASS_CONTENTS_INLINE);
  const bool single = src.samples == VK_SAMPLE_COUNT_1_BIT;
  dfn.vkCmdBindPipeline(cmd, VK_PIPELINE_BIND_POINT_GRAPHICS,
                        single ? copy_pipeline_single_ : copy_pipeline_);
  const VkViewport viewport{0.0f, 0.0f, float(depth_copy.width), float(depth_copy.height),
                            0.0f, 1.0f};
  dfn.vkCmdSetViewport(cmd, 0, 1, &viewport);
  dfn.vkCmdSetScissor(cmd, 0, 1, &area);
  dfn.vkCmdBindDescriptorSets(cmd, VK_PIPELINE_BIND_POINT_GRAPHICS, copy_layout_, 0, 1,
                              &src.copy_set, 0, nullptr);
  // The game's choice (D3D flags bits 4-6: 1-4 = its sample 0-3; nothing or
  // an average = sample 0, as the GPU treats a depth resolve), as a Vulkan
  // sample.
  const uint32_t xbox_sample = r.sample_select >= 1 && r.sample_select <= 4
                                   ? uint32_t(r.sample_select - 1)
                                   : 0u;
  const DepthCopyParams params{rect.x0 - rect.dx, rect.y0 - rect.dy,
                               single ? 0 : VulkanSampleOf(xbox_sample, src.samples), 0};
  dfn.vkCmdPushConstants(cmd, copy_layout_, VK_SHADER_STAGE_FRAGMENT_BIT, 0, sizeof(params),
                         &params);
  dfn.vkCmdDraw(cmd, 3, 1, 0, 0);
  dfn.vkCmdEndRenderPass(cmd);
  Transition(depth_copy, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL, cmd);
  Transition(stencil_copy, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL, cmd);
}

}  // namespace native
