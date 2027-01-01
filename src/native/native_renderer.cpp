// =============================================================================
// native/native_renderer.cpp -- see native_renderer.h for the why and how
// =============================================================================

#include "native_renderer.h"
#include "../debug/performance_report.h"
#include "../version_overlay.h"
#include "d3d_draw_skip.h"
#include "widescreen.h"
#include "../players/split_screen.h"


#include <algorithm>
#if defined(__linux__)
#include <pthread.h>
#endif
#include <cstdlib>
#include <string>
#include <chrono>
#if defined(__x86_64__) || defined(_M_X64)
#include <immintrin.h>  // __rdtsc (TickTimer)
#endif
#include <cstddef>
#include <atomic>
#include <cstring>
#include <initializer_list>
#include <unordered_map>
#include <unordered_set>

#include <rex/graphics/command_processor.h>
#include <rex/logging.h>
#include <rex/runtime.h>
#include <rex/ui/keybinds.h>
#include <rex/ui/vulkan/util.h>

#include "../pddi/intercept.h"
#include "../pddi/trace.h"
#include "../system/command_ring.h"
#include "../system/display_swap.h"
#include "ab_capture.h"
#include "guest.h"
#include "recorder.h"
#include "scan.h"
#include "spotter.h"
#include "../overlay_banner.h"
#include "../data/fight_tree.h"

// THE RENDERER, A LAUNCH SETTING (2026-11-21, findings/71 + findings/32 s.14):
// "native" (default) = the port's renderer is the only one: the port reads the
// game's GPU commands itself (system/command_ring.h), the SDK's emulated GPU
// gets none and does no work, and the game's main heap leaves the console's
// physical memory (system/game_memory.cpp). "emulated" = the emulated Xbox 360
// GPU runs too, like before: the session starts on its picture, the Options
// Renderer row offers Emulated Only / Emulated / Native / Native Only, the Tools
// menu switches pictures and opens the second window (dual mode), photos are
// pairs; the console's 512 MB memory limits apply. For comparing with the
// original's picture and the renderer research tools (A/B captures, emulated
// resolves, the gamma check).
REXCVAR_DEFINE_INT32(particle_resolution, 0, "CrashMoM",
                     "Native renderer: see-through glows and smoke drawn at 0 = full resolution (original), 1 = half, "
                     "2 = quarter, then put on the picture (much less GPU work where many overlap)");
// THE FRAME PLAN (frame_plan.h, docs/findings/73).
REXCVAR_DEFINE_INT32(native_frame_plan, 2, "CrashMoM",
                     "Native renderer: 2 = the whole frame is planned first and only what shows on the screen is done "
                     "(same picture, much less GPU work), 1 = only repeated and unread copies are left out, "
                     "0 = every command exactly as the game gives it");
REXCVAR_DEFINE_BOOL(debug_frame_plan_check, false, "CrashMoM",
                    "Debug: draw every frame twice, planned and exactly as the game asks, and compare the two "
                    "pictures pixel by pixel (slow; the log says how many frames differ and by how much)");
REXCVAR_DEFINE_INT32(texture_filtering, 16, "CrashMoM",
                     "Native renderer: the most samples a slanted surface's texture gets (anisotropic filtering): 16 = "
                     "as the game asks, 8, 4, 2, 1 = plain filtering (less GPU work, blurrier ground in the distance)");
REXCVAR_DEFINE_BOOL(native_fresh_input, true, "CrashMoM",
                    "Native renderer: on a GPU that can't keep up, wait for it BEFORE the game reads the controller "
                    "for the next frame, not after: the same frame rate, but the picture answers one to two frames "
                    "sooner");
REXCVAR_DEFINE_INT32(debug_gpu_slowdown, 1, "CrashMoM",
                     "Debug: every native draw is sent N times (1-16) = the GPU work of a card N times slower, "
                     "same proportions (test what weak GPUs feel; see-through effects look wrong meanwhile)");
REXCVAR_DEFINE_STRING(renderer, "native", "CrashMoM",
                      "Launch setting: 'native' = only the port's own renderer, no emulated GPU (default); "
                      "'emulated' = the emulated Xbox 360 GPU runs too (the original's picture, renderer switch, "
                      "second window; the console's 512 MB memory limits)")
    .lifecycle(rex::cvar::Lifecycle::kRequiresRestart);
// NATIVE ONLY (2026-09-30, experimental): a preview of
// the finish line, where our renderer replaces the emulated GPU. The emulated
// GPU normally keeps drawing every frame even while nobody sees its picture,
// so the native picture paid for BOTH renderers (the GPU was the bottleneck:
// SwapBuffers waited ~15 ms/frame in the Ratcicle Kingdom). With this flag the
// emulated GPU skips all its draws and resolves (SDK patch 0009, GPU flag
// "skip_draws") whenever the main window shows our picture; F9 back to the
// emulated picture turns it on again (its first frame or two can show stale
// leftovers). Dual mode keeps it on (its picture is in the main window).
// Known gaps: an F10 photo holds our picture only (ab_capture.h, NATIVE
// ONLY; until 2026-10-01 it froze the game 3 s waiting for the emulated
// one), and anything the game READS BACK from an emulated resolve (none
// known) would go stale.
REXCVAR_DEFINE_BOOL(native_only, true, "CrashMoM",
                    "With --renderer=emulated: stop the emulated GPU's drawing while the native picture is in the "
                    "main window (switching back turns it on again)");
// EMULATED ONLY (2026-09-30, the mirror image of --native_only): the plain
// emulated game as a clean baseline to compare
// with. Starts on the emulated picture and locks it there: F9 and F8 (dual
// mode) do nothing, so our renderer never draws (it only records a frame
// while its picture is on a screen). What stays: the hooks watching the
// game's renderer calls (a few function calls per draw, nothing drawn) and
// F10 photos of the screen.
REXCVAR_DEFINE_BOOL(emulated_only, false, "CrashMoM",
                    "Only the emulated GPU's picture: renderer switch and second window locked, the native renderer never "
                    "draws. The baseline to compare --native_only with");
// MOVIE BACKDROP (2026-11-09, prototype): in a picture wider than 16:9 the
// movies (16:9 videos) leave the sides black; this fills them with the same
// movie zoomed in, blurred and darkened (shaders/bink.*).
REXCVAR_DEFINE_STRING(debug_draw_list_dir, "", "CrashMoM",
                      "Debug: write EVERY frame's draw list (the F10 photo's _draws.txt) into this folder, "
                      "named by wall-clock time; switch it with the console's `flag` for a moment only");
REXCVAR_DEFINE_BOOL(native_prepare_on_thread, true, "CrashMoM",
                    "Native renderer: also look up the frame's textures, meshes and pipelines on the record thread, "
                    "in frames where nothing of them changed (false = always on the game's main thread)");
REXCVAR_DEFINE_BOOL(native_record_thread, true, "CrashMoM",
                    "Native renderer: record the render passes, the present and the submit on a thread of their "
                    "own while the game goes on with its next frame (false = all on the game's main thread)");
// MOVIE SIDES (2026-11-09 flag movie_backdrop; 2026-12-09 a choice of looks):
// a movie stays 16:9 in a wider picture. What fills the sides: 0 black (the
// movie's own bars), 1 BLURRED (the frame zoomed over the whole picture,
// blurred and darkened), 2 AURORA (each side glows with the colours of the
// movie's nearest edge, flowing out in soft curtains and fading to black).
REXCVAR_DEFINE_INT32(movie_sides, 1, "CrashMoM",
                     "Widescreen: what fills the sides of a 16:9 movie in a wider picture: 0 black, "
                     "1 blurred zoomed copy of the movie (default), 2 aurora glow from the movie's edges; "
                     "1 and 2 also narrow 3D cutscenes to their 16:9 framing with the same sides");
// EMULATED EVERY NTH FRAME (2026-10-03): with both renderers drawing (dual
// mode, or our picture in the main window without --native_only), the host
// GPU was ~97% busy at 60 fps in a quiet spot of the Ice Prison and busier
// scenes dropped frames, which made dual-mode testing painful. The emulated
// GPU now draws (and presents) only every Nth frame (SDK patch 0013, GPU flag
// draw_every_nth_frame): each frame it does draw is complete and exactly the
// original look, its window just moves at 1/N of the game's frame rate. The
// game and our picture are untouched. Photos (F10) and A/B captures put it
// back to every frame while they run (ab_capture::HoldEmulatedEveryFrame),
// so a pair is always the same frame from both renderers. 1 = old behaviour.
// The emulated picture alone (no native picture anywhere) always draws
// every frame.
REXCVAR_DEFINE_INT32(emulated_draw_every, 2, "CrashMoM",
                     "While our renderer draws too (dual mode, or the native picture): the "
                     "emulated GPU draws every Nth frame (1 = every frame, 2 = half the work)")
    .range(1, 4)
    .lifecycle(rex::cvar::Lifecycle::kHotReload);
// How we found the 25% darkening of the hub (docs/findings/10): with the
// emulated GPU's own resolves (the scene it rendered) fed into our later
// passes, our picture matched the emulated one exactly, which pinned the
// difference on our 3D pass (a stencil-masked quad drawn without stencil).
// Graphics driver step 3 (src/system/display_swap.cpp): compare D3D's display
// gamma ramp, which the present pass now uses, with the emulated GPU's copy.
REXCVAR_DEFINE_BOOL(debug_gamma_check, false, "CrashMoM",
                    "Log whether D3D's display gamma ramp (used by the native renderer) and "
                    "the emulated GPU's copy agree, each time the game sends a new one");
REXCVAR_DEFINE_BOOL(debug_native_emulated_resolves, false, "CrashMoM",
                    "Debug: the native renderer samples the emulated GPU's resolved textures "
                    "instead of its own. Needs --readback_resolve=full (the emulator then copies "
                    "each resolve back into guest memory)");
// The sharpening filter's strength (present pass, docs/findings/41).
REXCVAR_DECLARE(int32_t, sharpening);  // effects/post_effects.cpp
REXCVAR_DECLARE(int32_t, colourblindness_mode);       // effects/post_effects.cpp
REXCVAR_DECLARE(int32_t, colourblindness_intensity);  // effects/post_effects.cpp
REXCVAR_DECLARE(bool, reduce_screen_flashes);  // effects/post_effects.cpp
REXCVAR_DEFINE_BOOL(native_pipelines_ahead, true, "CrashMoM",
                    "Make the graphics driver's programs (pipelines) on a thread of their own from launch on, "
                    "instead of in the frame that first needs one (restart)");
REXCVAR_DECLARE(int32_t, smooth_cutouts);  // effects/post_effects.cpp
// Texture write watch (write_watch.h, docs/findings/20): on = a texture is
// re-hashed only when its memory was written. Off = every used texture is
// hashed every frame (the old way): to measure the difference, or to rule
// the watch out if a texture ever looks stale.
REXCVAR_DEFINE_INT32(texture_sharpness, 0, "CrashMoM",
                     "Native renderer: how sharp textures stay in the distance and at angles: 0 original, "
                     "1 sharper, 2 sharpest (a more detailed mip level: crisper, a little more shimmer)")
    .range(0, 2);
REXCVAR_DEFINE_BOOL(debug_native_write_watch, true, "CrashMoM",
                    "Native renderer: re-check a texture only when the game wrote to its memory "
                    "(off: hash every texture every frame)");

namespace {

// SPIR-V of src/native/shaders/*, compiled by glslc at build time
// (CMakeLists.txt, into <build>/shaders/). Each file is "{0x07230203,...}".
constexpr uint32_t kSimpleVs[] =
#include "simple.vert.h"
    ;
constexpr uint32_t kSimpleFs[] =
#include "simple.frag.h"
    ;
constexpr uint32_t kBinkVs[] =
#include "bink.vert.h"
    ;
constexpr uint32_t kBinkFs[] =
#include "bink.frag.h"
    ;
constexpr uint32_t kLitVs[] =
#include "lit.vert.h"
    ;
constexpr uint32_t kLitFs[] =
#include "lit.frag.h"
    ;
constexpr uint32_t kCharacterVs[] =
#include "character.vert.h"
    ;
constexpr uint32_t kCharacterFs[] =
#include "character.frag.h"
    ;
constexpr uint32_t kShadowVs[] =
#include "shadow.vert.h"
    ;
constexpr uint32_t kShadowFs[] =
#include "shadow.frag.h"
    ;
constexpr uint32_t kReflectVs[] =
#include "reflect.vert.h"
    ;
constexpr uint32_t kReflectFs[] =
#include "reflect.frag.h"
    ;
constexpr uint32_t kParticleVs[] =
#include "particle.vert.h"
    ;
constexpr uint32_t kParticleFs[] =
#include "particle.frag.h"
    ;
constexpr uint32_t kParticleLayerFs[] =
#include "particle_layer.frag.h"
    ;
constexpr uint32_t kFullScreenVs[] =  // one triangle over the target (render_targets' depth copy uses it too)
#include "depth_copy.vert.h"
    ;
constexpr uint32_t kWaterVs[] =
#include "water.vert.h"
    ;
constexpr uint32_t kWaterFs[] =
#include "water.frag.h"
    ;
constexpr uint32_t kDofVs[] =
#include "dof.vert.h"
    ;
constexpr uint32_t kDofFs[] =
#include "dof.frag.h"
    ;
constexpr uint32_t kFxGridFs[] =
#include "fxgrid.frag.h"
    ;
constexpr uint32_t kBumpMegaVs[] =
#include "bumpmega.vert.h"
    ;
constexpr uint32_t kBumpMegaFs[] =
#include "bumpmega.frag.h"
    ;
constexpr uint32_t kPresentVs[] =
#include "present.vert.h"
    ;
constexpr uint32_t kPresentFs[] =
#include "present.frag.h"
    ;

// The present pass's push constants (shaders/present.frag, PresentPush):
// std430-style layout, six 4-byte values in this order.
struct PresentPushConstants {
  float sharpness = 0.0f;   // 0 off .. 1 strongest
  int32_t cvd_mode = 0;     // colourblindness_mode: 0 off, 1-8
  float intensity = 1.0f;   // colourblindness_intensity / 100
  float sides_wide = 1.0f;  // 3D CUTSCENE SIDES: aspect / 16:9
  int32_t sides_style = 0;  // movie_sides: 0 none, 1 blurred, 2 aurora
  float sides_amount = 0.0f;  // 0 wide picture .. 1 sides covered
  float sides_top = 0.0f;     // CINEMA FRAME: its top in our frame (v 0..1)
  float sides_height = 1.0f;  //   and its height (1 = the whole frame)
};
static_assert(sizeof(PresentPushConstants) == 32, "matches PresentPush in present.frag");

// Push constants of the simple material: same layout as SimpleParams in
// shaders/simple_params.glsl.
struct SimpleParams {
  float mvp[16];
  float tint_fade[4];
  float texture_size_fog_range[4];     // xy texture size, zw fog start / end
  float alpha_ref_fog_colour[4];       // x alpha reference, yzw fog colour
  uint32_t flags[4];
};
static_assert(sizeof(SimpleParams) == 128, "the push constant size every GPU supports");
constexpr uint32_t kFlagTextured = 1, kFlagPalettized = 2, kFlagFadeRgb = 4, kFlagAlphaTest = 8;
// The vertex has no colour (white is used) / no texture coordinates (0, 0).
constexpr uint32_t kFlagNoColour = 16, kFlagNoUv = 32;
constexpr uint32_t kFlagFog = 64;  // distance fog on (simple_params.glsl)
constexpr uint32_t kFlagFxAdd = 128;  // fx grid: add the colour, else multiply (fxgrid.frag)
// Proximity lights / Fx shadows on: they're in the draw's LitParams block
// (the recorder gives a simple draw one only then; simple_params.glsl).
constexpr uint32_t kFlagLights = 256;
// Debug (F11, spotter.h): this draw is painted magenta (motion trails).
constexpr uint32_t kFlagHighlight = 512;
// A prop in the free camera's way (simple_params.glsl kFlagSeeThrough). Bit 14:
// the one still free in PipelineKey::known.
constexpr uint32_t kFlagSeeThrough = 16384;
// Reduce Screen Flashes (the `reduce_screen_flashes` setting, findings/65):
// the fx grid's screen-wide glow / tint (fxgrid.frag), the attack ribbons
// (motion trails) and any glowing (additive / subtractive) simple mesh, e.g.
// a titan ability's energy (simple.frag), kept at a fraction of their light.
constexpr uint32_t kFlagCalmFx = 1024;

// Push constants of the Bink material (shaders/bink.*): the game's movie
// pixel shader constants c0..c3, and the game's screen size (its movie quad
// is in screen pixels).
struct BinkParams {
  float c[16];
  float screen_size[4];
};
// Texture bindings of a draw (the same set layout for every material):
//   simple:     0 texture, 1 its palette
//   Bink:       0 Y, 1 Cr, 2 Cb (the movie's planes)
//   lit simple: 0 texture, 3 its palette
//   character:  0 diffuse, 1 normal map, 2 blend ("evil") map,
//               3 diffuse palette, 4 normal-map palette
//   shadow:     0 the stencil copy
//   reflect:    0 texture, 1 the reflection (sphere map), 3 texture's palette
//   particle:   0 texture, 1 the scene's depth copy, 8 texture's palette
//               (the game's own sampler numbers)
//   water:      0-8 = the game's samplers 0-8 (guest.h: diffuse, distortion,
//               scene copy, depth copy, normal map, 2 animation frames,
//               reflection picture, reflection mask)
//   depth of field: 0 the picture so far, 1 the scene's depth copy (the
//               game's sampler numbers)
//   fx grid:    0 the picture so far (the game's sampler 0)
//   bump mega:  0-8 = the game's samplers (guest.h: diffuse, normal map,
//               reflection, its mask, the picture so far, -, -, the two
//               palettes)
// Unused bindings get the 1x1 white texture. Binding 9 is the draw's
// MaterialBlock (frame.h: LitParams, shaders/lit_params.glsl, for the lit,
// character and reflect materials; ShadowParams, shaders/shadow.*;
// ParticleParams, shaders/particle_params.glsl; WaterParams,
// shaders/water_params.glsl; DofParams, shaders/dof_params.glsl). It was
// binding 5 until water needed 9 textures.
constexpr uint32_t kTexturesPerDraw = 9;
constexpr uint32_t kBlockBinding = 9;
// Uniform buffer blocks must start at a multiple of the GPU's
// minUniformBufferOffsetAlignment, which Vulkan caps at 256.
constexpr size_t kUniformAlignment = 256;
static_assert(sizeof(native::MaterialBlock) % kUniformAlignment == 0);

void DumpDrawListEveryFrame(const native::Frame& frame, const native::TextureCache& textures,
                            const char* (*name)(native::Material));  // (below, --debug_draw_list_dir)

// A material's name for the log (the game's class).
const char* MaterialName(native::Material m) {
  switch (m) {
    case native::Material::kSimple: return "xnSimpleShader";
    case native::Material::kMotionTrail: return "xnMotionTrailShader";
    case native::Material::kBink: return "xnBinkShader";
    case native::Material::kLitSimple: return "xnSimpleShader (lit)";
    case native::Material::kCharacter: return "xnCharacterRimShader";
    case native::Material::kShadow: return "xnShadowShader";
    case native::Material::kReflect: return "xnReflectShader";
    case native::Material::kParticle: return "xnParticleShader";
    case native::Material::kWater: return "xnWaterSpecularShader";
    case native::Material::kDof: return "xnDOFShader";
    case native::Material::kFxGrid: return "xnFxGridShader";
    case native::Material::kBumpMega: return "xnBumpMegaShader";
  }
  return "?";
}

// The GPU profile's section for a draw (gpu_profiler.h): plain words, and
// the two kinds of particle apart, because overlapping glows (additive or
// subtractive: fade_rgb) are the effects players report as slow (issue #42).
// Literals only: the profiler keeps the pointers.
const char* GpuSectionOf(const native::DrawCommand& d) {
  switch (d.material) {
    case native::Material::kSimple:
      return d.mesh ? "world meshes (simple)" : "simple immediate (HUD, sprites, fades)";
    case native::Material::kLitSimple: return d.mesh ? "lit meshes" : "lit immediate";
    case native::Material::kMotionTrail: return "motion trails";
    case native::Material::kBink: return "movies";
    case native::Material::kCharacter: return "characters";
    case native::Material::kShadow: return "shadows";
    case native::Material::kReflect: return "reflective (sphere map)";
    case native::Material::kParticle: return d.fade_rgb ? "particles: glows (fade RGB)" : "particles: other";
    case native::Material::kWater: return "water";
    case native::Material::kDof: return "depth of field (+ motion blur)";
    case native::Material::kFxGrid: return "screen flash (fx grid)";
    case native::Material::kBumpMega: return "bump (ice, crystals)";
  }
  return "other draws";
}

// The materials whose parameters are in a MaterialBlock (no push constants).
bool UsesBlock(native::Material m) {
  return m == native::Material::kLitSimple || m == native::Material::kCharacter ||
         m == native::Material::kShadow || m == native::Material::kReflect ||
         m == native::Material::kParticle || m == native::Material::kWater ||
         m == native::Material::kDof || m == native::Material::kBumpMega;
}

// --- Xbox GPU enums -> Vulkan (numbering from the SDK's xenos.h) -------------

VkBlendFactor ToBlendFactor(uint8_t factor) {
  switch (factor) {
    case 0: return VK_BLEND_FACTOR_ZERO;
    case 1: return VK_BLEND_FACTOR_ONE;
    case 4: return VK_BLEND_FACTOR_SRC_COLOR;
    case 5: return VK_BLEND_FACTOR_ONE_MINUS_SRC_COLOR;
    case 6: return VK_BLEND_FACTOR_SRC_ALPHA;
    case 7: return VK_BLEND_FACTOR_ONE_MINUS_SRC_ALPHA;
    case 8: return VK_BLEND_FACTOR_DST_COLOR;
    case 9: return VK_BLEND_FACTOR_ONE_MINUS_DST_COLOR;
    case 10: return VK_BLEND_FACTOR_DST_ALPHA;
    case 11: return VK_BLEND_FACTOR_ONE_MINUS_DST_ALPHA;
    case 12: return VK_BLEND_FACTOR_CONSTANT_COLOR;
    case 13: return VK_BLEND_FACTOR_ONE_MINUS_CONSTANT_COLOR;
    case 14: return VK_BLEND_FACTOR_CONSTANT_ALPHA;
    case 15: return VK_BLEND_FACTOR_ONE_MINUS_CONSTANT_ALPHA;
    case 16: return VK_BLEND_FACTOR_SRC_ALPHA_SATURATE;
    default: return VK_BLEND_FACTOR_ONE;
  }
}

VkBlendOp ToBlendOp(uint8_t op) {
  switch (op) {
    case 1: return VK_BLEND_OP_SUBTRACT;
    case 2: return VK_BLEND_OP_MIN;
    case 3: return VK_BLEND_OP_MAX;
    case 4: return VK_BLEND_OP_REVERSE_SUBTRACT;
    default: return VK_BLEND_OP_ADD;
  }
}

VkPrimitiveTopology ToTopology(native::Topology topology) {
  switch (topology) {
    case native::Topology::kTriangleStrip: return VK_PRIMITIVE_TOPOLOGY_TRIANGLE_STRIP;
    case native::Topology::kLineList: return VK_PRIMITIVE_TOPOLOGY_LINE_LIST;
    case native::Topology::kLineStrip: return VK_PRIMITIVE_TOPOLOGY_LINE_STRIP;
    case native::Topology::kPointList: return VK_PRIMITIVE_TOPOLOGY_POINT_LIST;
    default: return VK_PRIMITIVE_TOPOLOGY_TRIANGLE_LIST;
  }
}

// xenos::ClampMode -> Vulkan. The "mirror once" and "halfway" variants need
// extensions or don't exist; the nearest plain mode is close enough for now.
VkSamplerAddressMode ToAddressMode(uint8_t clamp) {
  switch (clamp) {
    case 0: return VK_SAMPLER_ADDRESS_MODE_REPEAT;
    case 1: return VK_SAMPLER_ADDRESS_MODE_MIRRORED_REPEAT;
    case 6:
    case 7: return VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_BORDER;
    default: return VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_EDGE;
  }
}

// The emulated GPU's copy of the display gamma table. The SDK only exposes
// it to CommandProcessor subclasses (a protected getter). A pointer to that
// member, formed inside a subclass, is an ordinary member-function pointer
// that may then be called on any CommandProcessor: C++'s sanctioned way to
// read a protected member from outside, without patching the SDK. Nothing
// ever creates a GammaRampReader.
struct GammaRampReader : rex::graphics::CommandProcessor {
  static const uint32_t* Table(const rex::graphics::CommandProcessor* gpu) {
    const auto getter = &GammaRampReader::gamma_ramp_256_entry_table;
    return reinterpret_cast<const uint32_t*>((gpu->*getter)());
  }
  // The brightness curve the emulated GPU applies (SDK patch 0015; static,
  // protected, so reached from here too).
  static uint32_t WithPower(uint32_t entry, double power) {
    return GammaRampEntryWithPower(entry, power);
  }
};

// D3D cull mode -> Vulkan culling AND which side is the front.
//
// The Xbox's D3D cull values are the GPU's PA_SU_SC_MODE_CNTL bits: bit 1 =
// cull back faces, bit 2 = "clockwise triangles are the front" (else
// counter-clockwise ones are). So 0 = no culling with counter-clockwise
// front faces, 2 = cull back faces with counter-clockwise front faces (so
// clockwise triangles vanish), 6 = cull back faces with clockwise front faces
// (counter-clockwise ones vanish). Which side is the front also decides
// which half of the two-sided stencil state a triangle uses (frame.h,
// Stencil): found with the soft character shadow, whose full-screen quad
// is clockwise, so with culling off it's a BACK face on the Xbox and uses
// the back-face stencil test (findings/12). Before that fix we always took
// clockwise as the front: culling came out the same, the stencil sides not.
//
// Our vertex shaders flip Y (D3D clip space points up, Vulkan's down), which
// makes Vulkan's framebuffer match the Xbox's screen orientation, so Vulkan's
// "clockwise" is clockwise as seen on screen, like the Xbox's.
struct Facing {
  VkCullModeFlags cull;
  VkFrontFace front;
};
Facing ToFacing(uint8_t d3d_cull) {
  const VkCullModeFlags cull = (d3d_cull & 2) ? VK_CULL_MODE_BACK_BIT : VK_CULL_MODE_NONE;
  const VkFrontFace front =
      (d3d_cull & 4) ? VK_FRONT_FACE_CLOCKWISE : VK_FRONT_FACE_COUNTER_CLOCKWISE;
  return {cull, front};
}

// NativeRenderer::Cost: adds the time until it goes out of scope to `sum_ms`.
using CostClock = std::chrono::steady_clock;
double MsSince(CostClock::time_point start) {
  return std::chrono::duration<double, std::milli>(CostClock::now() - start).count();
}
struct CostTimer {
  explicit CostTimer(double& sum_ms) : sum(sum_ms), start(CostClock::now()) {}
  ~CostTimer() { sum += MsSince(start); }
  double& sum;
  CostClock::time_point start;
};

// The same for the PER-DRAW timings (each texture and mesh-buffer lookup,
// ~2,000 a frame on Wumpa Island): two clock_gettime calls each were 1.3% of
// the game thread uncapped (findings/57 s.16), only to fill the cost line. So
// these count the CPU's time-stamp counter (one instruction, no system call)
// into a tick sum, which LogCost turns into ms with the counter's rate as
// measured against the steady clock since the first tick (TicksToMs). CPUs of
// the last ~15 years run that counter at a fixed rate whatever the clock speed
// ("invariant TSC"); elsewhere the steady clock in ns stands in for it.
#if defined(__x86_64__) || defined(_M_X64)
inline uint64_t Ticks() { return __rdtsc(); }
#else
inline uint64_t Ticks() {
  return uint64_t(std::chrono::duration_cast<std::chrono::nanoseconds>(
                      CostClock::now().time_since_epoch()).count());
}
#endif
struct TickTimer {
  explicit TickTimer(uint64_t& sum_ticks) : sum(sum_ticks), start(Ticks()) {}
  ~TickTimer() { sum += Ticks() - start; }
  uint64_t& sum;
  uint64_t start;
};
// Ticks -> ms: the counter's rate since the program started (both clocks
// read once here per log line, ~every 300 frames).
const uint64_t g_tick0 = Ticks();
const CostClock::time_point g_clock0 = CostClock::now();
double TicksToMs(uint64_t ticks) {
  const double ms = MsSince(g_clock0);
  const uint64_t elapsed = Ticks() - g_tick0;
  return ms > 0 && elapsed > 0 ? double(ticks) * ms / double(elapsed) : 0.0;
}

}  // namespace

// xenos::CompareFunction and VkCompareOp use the same numbering (0 never,
// 1 less, 2 equal, 3 less-equal, 4 greater, 5 not-equal, 6 greater-equal,
// 7 always), so depth functions pass through unchanged.
static_assert(VK_COMPARE_OP_GREATER == 4 && VK_COMPARE_OP_ALWAYS == 7);

NativeRenderer::PipelineKey NativeRenderer::MakePipelineKey(const native::DrawCommand& d,
                                                            bool has_depth,
                                                            VkSampleCountFlagBits samples) {
  PipelineKey key{};
  key.samples = uint8_t(samples);
  key.material = uint8_t(d.material);
  // Smooth cut-outs (leaves, fences): an opaque alpha-tested draw of the simple or
  // lit-simple material ("alpha > reference" = Xbox compare function 4) on a
  // multisampled surface gets coverage from its alpha instead of a hard discard.
  key.alpha_to_coverage = samples != VK_SAMPLE_COUNT_1_BIT && REXCVAR_GET(smooth_cutouts) != 0 &&
                          d.alpha_test && d.alpha_func == 4 && !d.blend.enable &&
                          (d.material == native::Material::kSimple ||
                           d.material == native::Material::kLitSimple);
  key.topology = uint8_t(d.topology);
  if (d.blend.enable) {
    key.blend_enable = 1;
    key.blend_op = d.blend.op;
    key.blend_src = d.blend.src;
    key.blend_dst = d.blend.dst;
  }
  key.depth_test = d.depth_test && has_depth;
  // Vulkan (like D3D) only writes depth where the depth test is on.
  key.depth_write = key.depth_test && d.depth_write;
  key.depth_func = key.depth_test ? d.depth_func : 7;
  key.cull = d.cull;
  key.colour_mask = d.colour_mask & 0xF;
  // D3D can't test stencil without a depth/stencil surface either.
  if (d.stencil.enable && has_depth) {
    const native::Stencil& st = d.stencil;
    key.stencil_enable = 1;
    key.stencil_front[0] = st.func & 7;
    key.stencil_front[1] = st.fail & 7;
    key.stencil_front[2] = st.depth_fail & 7;
    key.stencil_front[3] = st.pass & 7;
    key.stencil_back[0] = st.back_func & 7;
    key.stencil_back[1] = st.back_fail & 7;
    key.stencil_back[2] = st.back_depth_fail & 7;
    key.stencil_back[3] = st.back_pass & 7;
  }
  key.stride = d.layout.stride;
  key.normal_offset = d.layout.normal;
  key.colour_offset = d.layout.colour;
  key.uv_offset = d.layout.uv;
  key.binormal_offset = d.layout.binormal;
  key.tangent_offset = d.layout.tangent;
  return key;
}

size_t NativeRenderer::PipelineKeyHash::operator()(const PipelineKey& k) const {
  uint64_t w[sizeof(PipelineKey) / 8];
  std::memcpy(w, &k, sizeof(w));
  uint64_t h = 0x632BE59BD9B4E019ull;
  for (uint64_t v : w) {
    h = (h ^ v) * 0x9E3779B97F4A7C15ull;
    h ^= h >> 29;
  }
  return size_t(h);
}

// -----------------------------------------------------------------------------
// Creation / destruction
// -----------------------------------------------------------------------------

std::unique_ptr<NativeRenderer> NativeRenderer::Create(rex::ui::Presenter* presenter,
                                                       const rex::graphics::CommandProcessor* gpu) {
  auto* vulkan_presenter = dynamic_cast<VulkanPresenter*>(presenter);
  if (!vulkan_presenter) {
    REXLOG_WARN("NativeRenderer: needs the Vulkan presenter; staying on the emulated picture");
    return nullptr;
  }
  std::unique_ptr<NativeRenderer> renderer(new NativeRenderer(vulkan_presenter, gpu));
  if (!renderer->Initialize()) {
    REXLOG_ERROR("NativeRenderer: Vulkan setup failed; staying on the emulated picture");
    return nullptr;  // the destructor cleans up whatever was created
  }
  return renderer;
}

NativeRenderer::NativeRenderer(VulkanPresenter* presenter,
                               const rex::graphics::CommandProcessor* gpu)
    : presenter_(presenter), gpu_(gpu), device_(presenter->vulkan_device()) {
  version_overlay::SetGraphicsCard(device_->properties().deviceName);  // the corner overlay's PC line
}

NativeRenderer::~NativeRenderer() {
  // Order matters: first make sure the game's main thread can't call us
  // any more (this waits for a frame in progress), then give the window back
  // to the emulated GPU, then wait for the GPU before destroying anything.
  native::spotter::Uninstall();
  native::ab_capture::SetNativeShownCheck(nullptr, nullptr);
  pddi::RemoveFrameEndListener(&FrameEndThunk, this);
  // The record thread: its last frame finished, then the thread itself.
  if (record_thread_.joinable()) {
    {
      std::unique_lock<std::mutex> lock(record_mutex_);
      record_cv_.wait(lock, [this] { return !record_job_; });
      record_quit_ = true;
    }
    record_cv_.notify_all();
    record_thread_.join();
  }
  native::recorder::Uninstall();
  for (VkPipeline pipeline : pipelines_ahead_.Stop()) {  // (never drawn with)
    device_->functions().vkDestroyPipeline(device_->device(), pipeline, nullptr);
  }
  rex::ui::UnregisterBind("bind_renderer");
  presenter_->SetGuestOutputExternal(false);
  if (tracker_) {
    tracker_->AwaitAllSubmissionsCompletion();
  }
  native::SetActiveGpuProfiler(nullptr);
  gpu_profiler_.Shutdown();
  native::SetActiveGpuFrameListing(nullptr);
  gpu_listing_.Shutdown();
  DestroyVulkanObjects();
  if (tracker_) {
    tracker_->Shutdown();
  }
}

bool NativeRenderer::Initialize() {
  const VulkanDevice::Functions& dfn = device_->functions();
  const VkDevice device = device_->device();
  tracker_ = std::make_unique<rex::ui::vulkan::VulkanSubmissionTracker>(device_);

  // --- Our frame image: the finished picture (the surface the game resolves
  //     into its frontbuffer is copied here), sampled by the present pass.
  //     The game's size until the first frame asks for another ---
  if (!CreateFrameImage(kWidth, kHeight)) {
    return false;
  }

  // --- Depth/stencil format for the game's depth surfaces: the first one
  //     the GPU supports ---
  const VulkanDevice* dev = device_;
  const auto& ifn = dev->vulkan_instance()->functions();
  for (VkFormat format : kDepthFormats) {
    VkFormatProperties props;
    ifn.vkGetPhysicalDeviceFormatProperties(dev->physical_device(), format, &props);
    if (props.optimalTilingFeatures & VK_FORMAT_FEATURE_DEPTH_STENCIL_ATTACHMENT_BIT) {
      depth_format_ = format;
      break;
    }
  }
  if (depth_format_ == VK_FORMAT_UNDEFINED) {
    REXLOG_ERROR("NativeRenderer: no depth/stencil format supported");
    return false;
  }
  {
    // Mesh and immediate vertex colours are read as B8G8R8A8 (frame.h).
    VkFormatProperties props;
    ifn.vkGetPhysicalDeviceFormatProperties(dev->physical_device(), VK_FORMAT_B8G8R8A8_UNORM,
                                            &props);
    if (!(props.bufferFeatures & VK_FORMAT_FEATURE_VERTEX_BUFFER_BIT)) {
      REXLOG_ERROR("NativeRenderer: the GPU can't read B8G8R8A8 vertex colours");
      return false;
    }
  }
  {
    // Depth copies are R32_SFLOAT images (render_targets.h). The depth of
    // field asks for them bilinear-filtered, which Vulkan doesn't promise for
    // 32-bit floats: where the GPU can't, they're point-sampled instead.
    VkFormatProperties props;
    ifn.vkGetPhysicalDeviceFormatProperties(dev->physical_device(), VK_FORMAT_R32_SFLOAT,
                                            &props);
    depth_copy_linear_ =
        (props.optimalTilingFeatures & VK_FORMAT_FEATURE_SAMPLED_IMAGE_FILTER_LINEAR_BIT) != 0;
  }
  {
    // The largest mip level bias a sampler may have (the SDK's device
    // properties don't carry it; Vulkan promises at least 2).
    VkPhysicalDeviceProperties props;
    ifn.vkGetPhysicalDeviceProperties(dev->physical_device(), &props);
    max_lod_bias_ = props.limits.maxSamplerLodBias;
  }

  // --- The game's render targets (surfaces) and resolved textures; its
  //     render pass is the one every draw pipeline is built for ---
  render_targets_ = std::make_unique<native::RenderTargets>(device_, kFrameFormat, depth_format_);
  if (!render_targets_->Initialize()) {
    return false;
  }

  // --- The materials: 9 textures, a MaterialBlock, push constants ---
  VkDescriptorSetLayoutBinding draw_bindings[kTexturesPerDraw + 1]{};
  for (uint32_t i = 0; i < kTexturesPerDraw; ++i) {
    draw_bindings[i].binding = i;
    draw_bindings[i].descriptorType = VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER;
    draw_bindings[i].descriptorCount = 1;
    draw_bindings[i].stageFlags = VK_SHADER_STAGE_FRAGMENT_BIT;
  }
  draw_bindings[kBlockBinding].binding = kBlockBinding;
  draw_bindings[kBlockBinding].descriptorType = VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER;
  draw_bindings[kBlockBinding].descriptorCount = 1;
  draw_bindings[kBlockBinding].stageFlags =
      VK_SHADER_STAGE_VERTEX_BIT | VK_SHADER_STAGE_FRAGMENT_BIT;
  VkDescriptorSetLayoutCreateInfo draw_set_info{
      VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_CREATE_INFO};
  draw_set_info.bindingCount = kTexturesPerDraw + 1;
  draw_set_info.pBindings = draw_bindings;
  if (dfn.vkCreateDescriptorSetLayout(device, &draw_set_info, nullptr, &draw_set_layout_) !=
      VK_SUCCESS) {
    return false;
  }
  VkPushConstantRange push_range{};
  push_range.stageFlags = VK_SHADER_STAGE_VERTEX_BIT | VK_SHADER_STAGE_FRAGMENT_BIT;
  push_range.size = sizeof(SimpleParams);
  VkPipelineLayoutCreateInfo draw_layout_info{VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO};
  draw_layout_info.setLayoutCount = 1;
  draw_layout_info.pSetLayouts = &draw_set_layout_;
  draw_layout_info.pushConstantRangeCount = 1;
  draw_layout_info.pPushConstantRanges = &push_range;
  if (dfn.vkCreatePipelineLayout(device, &draw_layout_info, nullptr, &draw_layout_) !=
      VK_SUCCESS) {
    return false;
  }
  if (!CreateWhiteTexture()) {
    return false;
  }
  texture_cache_ = std::make_unique<native::TextureCache>(device_);
  buffer_cache_ = std::make_unique<native::BufferCache>(device_);
  // Immediate vertices and indices; also the staging source of the gamma
  // ramp (TRANSFER_SRC).
  // Pages of 32 MiB: skinned characters are ~130 KB of vertices per draw,
  // and the whole frame's vertices go up as ONE request (PrepareScene), which
  // must fit in a page. 2026-12-09: 8 MiB was too small for four split-screen
  // views (each view draws every character again: ~8.8 MB on Wumpa Island
  // with four Crashes) -> every frame dropped, the picture a flat colour.
  // Pages are only made as needed (one or two in flight per frame).
  vertex_pool_ = std::make_unique<rex::ui::vulkan::VulkanUploadBufferPool>(
      device_,
      VK_BUFFER_USAGE_VERTEX_BUFFER_BIT | VK_BUFFER_USAGE_INDEX_BUFFER_BIT |
          VK_BUFFER_USAGE_TRANSFER_SRC_BIT,
      32u << 20);
  uniform_pool_ = std::make_unique<rex::ui::vulkan::VulkanUploadBufferPool>(
      device_, VK_BUFFER_USAGE_UNIFORM_BUFFER_BIT);
  if (!CreateGammaImage()) {
    return false;
  }

  // --- Present pass: our image -> the presenter's guest-output image ---
  // The presenter wants that image left in SHADER_READ_ONLY_OPTIMAL for its
  // fragment shaders (VulkanPresenter::kGuestOutputInternal*).
  present_pass_ = CreateRenderPass(VulkanPresenter::kGuestOutputFormat,
                                   VK_ATTACHMENT_LOAD_OP_DONT_CARE,
                                   VulkanPresenter::kGuestOutputInternalStageMask,
                                   VulkanPresenter::kGuestOutputInternalAccessMask);
  if (!present_pass_) {
    return false;
  }
  VkSamplerCreateInfo sampler_info{VK_STRUCTURE_TYPE_SAMPLER_CREATE_INFO};
  sampler_info.magFilter = VK_FILTER_LINEAR;
  sampler_info.minFilter = VK_FILTER_LINEAR;
  sampler_info.mipmapMode = VK_SAMPLER_MIPMAP_MODE_NEAREST;
  sampler_info.addressModeU = VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_EDGE;
  sampler_info.addressModeV = VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_EDGE;
  sampler_info.addressModeW = VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_EDGE;
  sampler_info.maxLod = 0.0f;
  if (dfn.vkCreateSampler(device, &sampler_info, nullptr, &present_sampler_) != VK_SUCCESS) {
    return false;
  }
  sampler_info.magFilter = sampler_info.minFilter = VK_FILTER_NEAREST;
  if (dfn.vkCreateSampler(device, &sampler_info, nullptr, &point_sampler_) != VK_SUCCESS) {
    return false;
  }
  // Binding 0: our frame; binding 1: the gamma ramp.
  VkDescriptorSetLayoutBinding present_bindings[2]{};
  for (uint32_t i = 0; i < 2; ++i) {
    present_bindings[i].binding = i;
    present_bindings[i].descriptorType = VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER;
    present_bindings[i].descriptorCount = 1;
    present_bindings[i].stageFlags = VK_SHADER_STAGE_FRAGMENT_BIT;
  }
  VkDescriptorSetLayoutCreateInfo set_layout_info{
      VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_CREATE_INFO};
  set_layout_info.bindingCount = 2;
  set_layout_info.pBindings = present_bindings;
  if (dfn.vkCreateDescriptorSetLayout(device, &set_layout_info, nullptr, &present_set_layout_) !=
      VK_SUCCESS) {
    return false;
  }
  VkDescriptorPoolSize pool_size{VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, 2 * uint32_t(kFramesInFlight)};
  VkDescriptorPoolCreateInfo pool_info{VK_STRUCTURE_TYPE_DESCRIPTOR_POOL_CREATE_INFO};
  pool_info.maxSets = uint32_t(kFramesInFlight);
  pool_info.poolSizeCount = 1;
  pool_info.pPoolSizes = &pool_size;
  if (dfn.vkCreateDescriptorPool(device, &pool_info, nullptr, &present_descriptor_pool_) !=
      VK_SUCCESS) {
    return false;
  }
  VkDescriptorSetAllocateInfo alloc_info{VK_STRUCTURE_TYPE_DESCRIPTOR_SET_ALLOCATE_INFO};
  alloc_info.descriptorPool = present_descriptor_pool_;
  alloc_info.descriptorSetCount = 1;
  alloc_info.pSetLayouts = &present_set_layout_;
  // The gamma ramp's image never changes; the picture's is written into the
  // slot's set when the frame is recorded (RecordAndSubmit).
  for (VkDescriptorSet& set : present_sets_) {
    if (dfn.vkAllocateDescriptorSets(device, &alloc_info, &set) != VK_SUCCESS) {
      return false;
    }
    VkDescriptorImageInfo image_desc{point_sampler_, gamma_view_, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL};
    VkWriteDescriptorSet write{VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET};
    write.dstSet = set;
    write.dstBinding = 1;
    write.descriptorCount = 1;
    write.descriptorType = VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER;
    write.pImageInfo = &image_desc;
    dfn.vkUpdateDescriptorSets(device, 1, &write, 0, nullptr);
  }
  VkPipelineLayoutCreateInfo present_layout_info{VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO};
  present_layout_info.setLayoutCount = 1;
  present_layout_info.pSetLayouts = &present_set_layout_;
  // The sharpening strength and the colour blindness mode / intensity
  // (shaders/present.frag, PresentPush = PresentPushConstants below).
  VkPushConstantRange present_push{VK_SHADER_STAGE_FRAGMENT_BIT, 0, sizeof(PresentPushConstants)};
  present_layout_info.pushConstantRangeCount = 1;
  present_layout_info.pPushConstantRanges = &present_push;
  if (dfn.vkCreatePipelineLayout(device, &present_layout_info, nullptr, &present_layout_) !=
      VK_SUCCESS) {
    return false;
  }
  present_pipeline_ = CreatePresentPipeline();
  if (!present_pipeline_) {
    return false;
  }

  // --- Per frame in flight: command buffer (graphics queue family: the
  //     presenter requires "graphics and compute queue 0" for guest-output
  //     work) and a descriptor pool for the draws' texture bindings ---
  for (FrameSlot& slot : slots_) {
    VkCommandPoolCreateInfo cmd_pool_info{VK_STRUCTURE_TYPE_COMMAND_POOL_CREATE_INFO};
    cmd_pool_info.flags = VK_COMMAND_POOL_CREATE_TRANSIENT_BIT;
    cmd_pool_info.queueFamilyIndex = device_->queue_family_graphics_compute();
    if (dfn.vkCreateCommandPool(device, &cmd_pool_info, nullptr, &slot.pool) != VK_SUCCESS) {
      return false;
    }
    VkCommandBufferAllocateInfo cmd_info{VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO};
    cmd_info.commandPool = slot.pool;
    cmd_info.level = VK_COMMAND_BUFFER_LEVEL_PRIMARY;
    cmd_info.commandBufferCount = 1;
    if (dfn.vkAllocateCommandBuffers(device, &cmd_info, &slot.cmd) != VK_SUCCESS) {
      return false;
    }
    // (Twice the draws: debug_frame_plan_check records every frame twice.)
    const VkDescriptorPoolSize draw_pool_sizes[2] = {
        {VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, 2 * kTexturesPerDraw * kMaxDrawsPerFrame},
        {VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER, 2 * kMaxDrawsPerFrame},
    };
    VkDescriptorPoolCreateInfo draw_pool_info{VK_STRUCTURE_TYPE_DESCRIPTOR_POOL_CREATE_INFO};
    draw_pool_info.maxSets = 2 * kMaxDrawsPerFrame;
    draw_pool_info.poolSizeCount = 2;
    draw_pool_info.pPoolSizes = draw_pool_sizes;
    if (dfn.vkCreateDescriptorPool(device, &draw_pool_info, nullptr, &slot.descriptor_pool) !=
        VK_SUCCESS) {
      return false;
    }
  }

  // --- Hook up: F9, the start setting, the game's calls, its frame end ---
  rex::ui::RegisterBind("bind_renderer", "" /* Tools menu (was F9) */,
                        "Switch the picture between the emulated GPU and the native renderer",
                        [this] {
                          if (emulated_only()) {
                            overlay_banner::Show("EMULATED ONLY",
                                                 "No switching with --emulated_only");
                            return;
                          }
                          // Graphics driver step 4: the port reads the GPU
                          // commands, the emulated GPU gets none: no picture
                          // of its own to switch to (system/command_ring.h).
                          if (command_ring::Wanted()) {
                            overlay_banner::Show("NATIVE ONLY",
                                                 "No emulated GPU this session (launch with renderer = emulated)");
                            return;
                          }
                          // Dual mode: each window already shows one picture.
                          if (window_presenter_.load(std::memory_order_relaxed)) {
                            overlay_banner::Show("DUAL MODE",
                                                 "No switching while the second window is open "
                                                 "(Tools closes it)");
                            REXLOG_INFO(
                                "NativeRenderer: no renderer switch while the native window is open "
                                "(the main window shows the emulated picture, the native window "
                                "ours; Tools closes it)");
                            return;
                          }
                          SetShowNative(!show_native());
                        });
  // F10: a photo of the next frame, from both renderers when ours is drawn
  // (main window on native, or the native window open; ab_capture.h: PNGs
  // into --photo_dir). With --debug_pddi_trace_dir (tools/play.sh --trace)
  // it also records every renderer call of that frame (pddi/trace.cpp).
  rex::ui::RegisterBind("bind_photo", "" /* Tools menu (was F10) */,
                        "Save a photo of the game (both renderers' pictures of one frame "
                        "while the native one is shown) into --photo_dir",
                        [this] {
                          native::ab_capture::RequestPhoto(native_drawn());
                          pddi::trace::RequestTrace();
                        });
  const std::string& start = REXCVAR_GET(renderer);
  if (start != "emulated" && start != "native") {
    REXLOG_WARN("NativeRenderer: unknown --renderer=\"{}\" (native or emulated): native", start);
  }
  if (REXCVAR_GET(native_only) && emulated_only()) {
    REXLOG_WARN("NativeRenderer: --native_only and --emulated_only together: emulated only wins");
  }
  // renderer = "native" (the default): the port reads the GPU commands
  // (command_ring.h), the emulated GPU gets none: Native Only all session.
  // renderer = "emulated": the emulated GPU runs, the session starts on its
  // picture (Options / the Tools menu switch from there).
  const bool ring = command_ring::Wanted();
  if (ring && !REXCVAR_GET(native_only)) rex::cvar::SetFlagByName("native_only", "true");
  REXLOG_INFO("NativeRenderer: {}", ring ? "the only renderer this session (no emulated GPU)"
                                         : "the emulated GPU runs too this session (--renderer=emulated)");
  SetShowNative(ring || (!emulated_only() && start == "native"));
  native::recorder::Install();
  // The record thread (native_renderer.h, RECORD THREAD), before the first
  // frame can be handed to it.
  record_thread_ = std::thread([this] { RecordThreadMain(); });
  if (REXCVAR_GET(native_pipelines_ahead)) {
    auto* runtime = rex::Runtime::instance();
    const std::filesystem::path cache = runtime ? runtime->cache_root() : std::filesystem::path();
    pipelines_ahead_.Start(
        [this](const native::PipelinesAhead::Key& bytes) {
          PipelineKey key;
          std::memcpy(&key, bytes.data(), sizeof(key));
          return MakePipeline(key);
        },
        std::filesystem::absolute(cache) / "native" / "pipelines.txt");
    WantPipelinesAhead();
  }
  // GPU time per kind of draw (gpu_profiler.h): before the first frame.
  if (gpu_profiler_.Initialize(device_, kFramesInFlight)) native::SetActiveGpuProfiler(&gpu_profiler_);
  if (gpu_listing_.Initialize(device_, kFramesInFlight)) native::SetActiveGpuFrameListing(&gpu_listing_);
  pddi::AddFrameEndListener(&FrameEndThunk, this);
  // Loud log lines when a material we're hunting shows up (spotter.h).
  native::spotter::Install(
      [](void* self) { return static_cast<NativeRenderer*>(self)->native_drawn(); }, this);
  // The debug console's `photo` = F10 (ab_capture::RequestPhotoLikeF10).
  native::ab_capture::SetNativeShownCheck(
      [](void* self) { return static_cast<NativeRenderer*>(self)->native_drawn(); }, this);
  REXLOG_INFO("NativeRenderer: ready ({}x{}), Tools menu (F1) switches emulated/native and takes photos",
              kWidth, kHeight);
  return true;
}

bool NativeRenderer::CreateWhiteTexture() {
  VkImageCreateInfo image_info{VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO};
  image_info.imageType = VK_IMAGE_TYPE_2D;
  image_info.format = VK_FORMAT_R8G8B8A8_UNORM;
  image_info.extent = {1, 1, 1};
  image_info.mipLevels = 1;
  image_info.arrayLayers = 1;
  image_info.samples = VK_SAMPLE_COUNT_1_BIT;
  image_info.tiling = VK_IMAGE_TILING_OPTIMAL;
  image_info.usage = VK_IMAGE_USAGE_SAMPLED_BIT | VK_IMAGE_USAGE_TRANSFER_DST_BIT;
  image_info.sharingMode = VK_SHARING_MODE_EXCLUSIVE;
  image_info.initialLayout = VK_IMAGE_LAYOUT_UNDEFINED;
  if (!rex::ui::vulkan::util::CreateDedicatedAllocationImage(
          device_, image_info, rex::ui::vulkan::util::MemoryPurpose::kDeviceLocal, white_image_,
          white_memory_)) {
    return false;
  }
  VkImageViewCreateInfo view_info{VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO};
  view_info.image = white_image_;
  view_info.viewType = VK_IMAGE_VIEW_TYPE_2D;
  view_info.format = VK_FORMAT_R8G8B8A8_UNORM;
  view_info.subresourceRange = rex::ui::vulkan::util::InitializeSubresourceRange();
  return device_->functions().vkCreateImageView(device_->device(), &view_info, nullptr,
                                                &white_view_) == VK_SUCCESS;
}

bool NativeRenderer::CreateGammaImage() {
  VkImageCreateInfo image_info{VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO};
  image_info.imageType = VK_IMAGE_TYPE_2D;
  image_info.format = VK_FORMAT_A2B10G10R10_UNORM_PACK32;  // sampling it is always supported
  image_info.extent = {256, 1, 1};
  image_info.mipLevels = 1;
  image_info.arrayLayers = 1;
  image_info.samples = VK_SAMPLE_COUNT_1_BIT;
  image_info.tiling = VK_IMAGE_TILING_OPTIMAL;
  image_info.usage = VK_IMAGE_USAGE_SAMPLED_BIT | VK_IMAGE_USAGE_TRANSFER_DST_BIT;
  image_info.sharingMode = VK_SHARING_MODE_EXCLUSIVE;
  image_info.initialLayout = VK_IMAGE_LAYOUT_UNDEFINED;
  if (!rex::ui::vulkan::util::CreateDedicatedAllocationImage(
          device_, image_info, rex::ui::vulkan::util::MemoryPurpose::kDeviceLocal, gamma_image_,
          gamma_memory_)) {
    return false;
  }
  VkImageViewCreateInfo view_info{VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO};
  view_info.image = gamma_image_;
  view_info.viewType = VK_IMAGE_VIEW_TYPE_2D;
  view_info.format = VK_FORMAT_A2B10G10R10_UNORM_PACK32;
  // The GPU register keeps red in the high bits, where this format has blue.
  view_info.components = {VK_COMPONENT_SWIZZLE_B, VK_COMPONENT_SWIZZLE_G, VK_COMPONENT_SWIZZLE_R,
                          VK_COMPONENT_SWIZZLE_ONE};
  view_info.subresourceRange = rex::ui::vulkan::util::InitializeSubresourceRange();
  return device_->functions().vkCreateImageView(device_->device(), &view_info, nullptr,
                                                &gamma_view_) == VK_SUCCESS;
}

void NativeRenderer::UpdateGammaRamp(VkCommandBuffer cmd, uint64_t submission) {
  // The game's current ramp, as the emulated GPU received it (it writes the
  // display's gamma registers through D3D; the SDK's command processor keeps
  // the table and applies it at every swap of the emulated picture). Read
  // from the main thread while the GPU thread may write it: a torn read only
  // ever mixes two ramps for one frame. Without an emulated GPU: identity.
  std::array<uint32_t, 256> ramp;
  // Graphics driver step 3 (src/system/display_swap.cpp): D3D's own ramp,
  // copied when D3D writes it, in the same layout. Falls back to the emulated
  // GPU's copy before D3D sent one (boot) or with --display_swap_native=false.
  uint32_t d3d_version = 0;
  if (display_swap::GammaRamp(ramp, &d3d_version)) {
    // --debug_gamma_check: after each new ramp from D3D, compare with the
    // emulated GPU's copy once it has caught up (it reads the ring later; up
    // to 60 frames allowed). They must agree entry for entry.
    static uint32_t checked_version = 0;
    static uint32_t frames_waited = 0;
    if (gpu_ && REXCVAR_GET(debug_gamma_check) && d3d_version != checked_version) {
      std::array<uint32_t, 256> emulated;
      std::memcpy(emulated.data(), GammaRampReader::Table(gpu_), sizeof(emulated));
      if (emulated == ramp || ++frames_waited > 60) {
        uint32_t differ = 0;
        for (uint32_t i = 0; i < 256; ++i) differ += emulated[i] != ramp[i];
        REXLOG_INFO("Gamma check: D3D's ramp #{} vs the emulated GPU's: {} of 256 entries differ "
                    "(waited {} frames)",
                    d3d_version, differ, frames_waited);
        checked_version = d3d_version;
        frames_waited = 0;
      }
    }
  } else if (gpu_) {
    std::memcpy(ramp.data(), GammaRampReader::Table(gpu_), sizeof(ramp));
  } else {
    for (uint32_t i = 0; i < 256; ++i) {
      const uint32_t v = i * 1023 / 255;
      ramp[i] = v | (v << 10) | (v << 20);
    }
  }
  // Brightness (the Options screen; SDK patch 0015): the same power on the
  // ramp the emulated GPU applies at its swap. A GPU-plugin flag: by name.
  static double power = 1.0;
  static uint32_t frames_since_read = 0;
  if (++frames_since_read >= 15) {  // a string parse: 4 times a second is plenty
    frames_since_read = 0;
    const std::string value = rex::cvar::GetFlagByName("gamma_ramp_power");
    power = value.empty() ? 1.0 : std::strtod(value.c_str(), nullptr);
    if (!(power > 0.0)) power = 1.0;
  }
  if (power != 1.0) {
    for (uint32_t& entry : ramp) {
      entry = GammaRampReader::WithPower(entry, power);
    }
  }
  if (gamma_uploaded_ && ramp == gamma_ramp_) {
    return;
  }
  VkBuffer buffer;
  VkDeviceSize offset;
  uint8_t* mapping = vertex_pool_->Request(submission, sizeof(ramp), 4, buffer, offset);
  if (!mapping) {
    return;
  }
  std::memcpy(mapping, ramp.data(), sizeof(ramp));
  const VulkanDevice::Functions& dfn = device_->functions();
  VkImageMemoryBarrier barrier{VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER};
  barrier.srcAccessMask = 0;  // earlier frames only read it: ordering is enough
  barrier.dstAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT;
  barrier.oldLayout = gamma_uploaded_ ? VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL
                                      : VK_IMAGE_LAYOUT_UNDEFINED;
  barrier.newLayout = VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL;
  barrier.srcQueueFamilyIndex = barrier.dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
  barrier.image = gamma_image_;
  barrier.subresourceRange = rex::ui::vulkan::util::InitializeSubresourceRange();
  dfn.vkCmdPipelineBarrier(cmd, VK_PIPELINE_STAGE_FRAGMENT_SHADER_BIT,
                           VK_PIPELINE_STAGE_TRANSFER_BIT, 0, 0, nullptr, 0, nullptr, 1, &barrier);
  VkBufferImageCopy region{};
  region.bufferOffset = offset;
  region.imageSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1};
  region.imageExtent = {256, 1, 1};
  dfn.vkCmdCopyBufferToImage(cmd, buffer, gamma_image_, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, 1,
                             &region);
  barrier.srcAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT;
  barrier.dstAccessMask = VK_ACCESS_SHADER_READ_BIT;
  barrier.oldLayout = VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL;
  barrier.newLayout = VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL;
  dfn.vkCmdPipelineBarrier(cmd, VK_PIPELINE_STAGE_TRANSFER_BIT,
                           VK_PIPELINE_STAGE_FRAGMENT_SHADER_BIT, 0, 0, nullptr, 0, nullptr, 1,
                           &barrier);
  gamma_ramp_ = ramp;
  gamma_uploaded_ = true;
}

void NativeRenderer::DestroyVulkanObjects() {
  const VulkanDevice::Functions& dfn = device_->functions();
  const VkDevice device = device_->device();
  using rex::ui::vulkan::util::DestroyAndNullHandle;
  for (FrameSlot& slot : slots_) {
    // Destroying the pools frees their command buffer / descriptor sets too.
    DestroyAndNullHandle(dfn.vkDestroyCommandPool, device, slot.pool);
    DestroyAndNullHandle(dfn.vkDestroyDescriptorPool, device, slot.descriptor_pool);
    slot.cmd = VK_NULL_HANDLE;
  }
  for (PresentFramebuffer& fb : present_framebuffers_) {
    dfn.vkDestroyFramebuffer(device, fb.framebuffer, nullptr);
  }
  present_framebuffers_.clear();
  DestroyAndNullHandle(dfn.vkDestroyPipeline, device, present_pipeline_);
  DestroyAndNullHandle(dfn.vkDestroyPipelineLayout, device, present_layout_);
  DestroyAndNullHandle(dfn.vkDestroyDescriptorPool, device, present_descriptor_pool_);
  present_sets_.fill(VK_NULL_HANDLE);
  present_views_.fill(VK_NULL_HANDLE);
  DestroyAndNullHandle(dfn.vkDestroyDescriptorSetLayout, device, present_set_layout_);
  DestroyAndNullHandle(dfn.vkDestroySampler, device, present_sampler_);
  DestroyAndNullHandle(dfn.vkDestroySampler, device, point_sampler_);
  DestroyAndNullHandle(dfn.vkDestroyImageView, device, gamma_view_);
  DestroyAndNullHandle(dfn.vkDestroyImage, device, gamma_image_);
  DestroyAndNullHandle(dfn.vkFreeMemory, device, gamma_memory_);
  DestroyAndNullHandle(dfn.vkDestroyRenderPass, device, present_pass_);

  texture_cache_.reset();
  buffer_cache_.reset();
  render_targets_.reset();
  check_targets_.reset();
  for (PlanCheck& check : plan_checks_) DestroyPlanCheck(check);
  vertex_pool_.reset();
  uniform_pool_.reset();
  for (auto& [key, pipeline] : pipelines_) {
    dfn.vkDestroyPipeline(device, pipeline, nullptr);
  }
  pipelines_.clear();
  for (VkPipeline& pipeline : layer_composite_pipelines_) {
    if (pipeline) dfn.vkDestroyPipeline(device, pipeline, nullptr);
    pipeline = VK_NULL_HANDLE;
  }
  for (auto& [key, sampler] : samplers_) {
    dfn.vkDestroySampler(device, sampler, nullptr);
  }
  samplers_.clear();
  sampler_slots_.fill(SamplerSlot{});
  DestroyAndNullHandle(dfn.vkDestroyImageView, device, white_view_);
  DestroyAndNullHandle(dfn.vkDestroyImage, device, white_image_);
  DestroyAndNullHandle(dfn.vkFreeMemory, device, white_memory_);
  DestroyAndNullHandle(dfn.vkDestroyPipelineLayout, device, draw_layout_);
  DestroyAndNullHandle(dfn.vkDestroyDescriptorSetLayout, device, draw_set_layout_);

  DestroyFrameImage();
}

// -----------------------------------------------------------------------------
// Building blocks
// -----------------------------------------------------------------------------

// A single-subpass render pass with one colour attachment that ends in
// SHADER_READ_ONLY_OPTIMAL, for whoever samples it next (`next_stages` /
// `next_access`: our present pass, or the presenter).
//
// It always starts from layout UNDEFINED: every pass overwrites the whole
// image, so the old contents may be discarded. The incoming dependency makes
// the write wait for the previous frame's readers (a fragment shader sampled
// this image, in an earlier submission on the same queue).
VkRenderPass NativeRenderer::CreateRenderPass(VkFormat format, VkAttachmentLoadOp load_op,
                                              VkPipelineStageFlags next_stages,
                                              VkAccessFlags next_access) {
  VkAttachmentDescription attachment{};
  attachment.format = format;
  attachment.samples = VK_SAMPLE_COUNT_1_BIT;
  attachment.loadOp = load_op;
  attachment.storeOp = VK_ATTACHMENT_STORE_OP_STORE;
  attachment.stencilLoadOp = VK_ATTACHMENT_LOAD_OP_DONT_CARE;
  attachment.stencilStoreOp = VK_ATTACHMENT_STORE_OP_DONT_CARE;
  attachment.initialLayout = VK_IMAGE_LAYOUT_UNDEFINED;
  attachment.finalLayout = VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL;
  VkAttachmentReference color_ref{0, VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL};
  VkSubpassDescription subpass{};
  subpass.pipelineBindPoint = VK_PIPELINE_BIND_POINT_GRAPHICS;
  subpass.colorAttachmentCount = 1;
  subpass.pColorAttachments = &color_ref;
  VkSubpassDependency dependencies[2]{};
  // In: earlier readers (fragment shaders) before our colour writes.
  dependencies[0].srcSubpass = VK_SUBPASS_EXTERNAL;
  dependencies[0].dstSubpass = 0;
  dependencies[0].srcStageMask = VK_PIPELINE_STAGE_FRAGMENT_SHADER_BIT | next_stages;
  dependencies[0].srcAccessMask = 0;  // write-after-read: ordering is enough
  dependencies[0].dstStageMask = VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT;
  dependencies[0].dstAccessMask =
      VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT | VK_ACCESS_COLOR_ATTACHMENT_READ_BIT;
  // Out: our colour writes visible to the next reader.
  dependencies[1].srcSubpass = 0;
  dependencies[1].dstSubpass = VK_SUBPASS_EXTERNAL;
  dependencies[1].srcStageMask = VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT;
  dependencies[1].srcAccessMask = VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT;
  dependencies[1].dstStageMask = next_stages;
  dependencies[1].dstAccessMask = next_access;
  VkRenderPassCreateInfo info{VK_STRUCTURE_TYPE_RENDER_PASS_CREATE_INFO};
  info.attachmentCount = 1;
  info.pAttachments = &attachment;
  info.subpassCount = 1;
  info.pSubpasses = &subpass;
  info.dependencyCount = 2;
  info.pDependencies = dependencies;
  VkRenderPass render_pass = VK_NULL_HANDLE;
  if (device_->functions().vkCreateRenderPass(device_->device(), &info, nullptr, &render_pass) !=
      VK_SUCCESS) {
    return VK_NULL_HANDLE;
  }
  return render_pass;
}

namespace {

// Exactly the paths used by the common soft additive sprites (findings/14 s.6).
constexpr uint32_t kSoftGlowFlags = native::kParticleTextured | native::kParticleFadeRgb |
                                    native::kParticleFog | native::kParticleSoft;

// Everything both kinds of pipelines share: shader stages, viewport + scissor
// as dynamic state (any size), one colour attachment. `depth_stencil`: null
// for a render pass without depth (the present pass).
// The simple material's flags for a draw (simple_params.glsl kFlag*): pushed
// with it, and compiled into its pipeline (GetPipeline).
uint32_t SimpleFlagsOf(const native::DrawCommand& d) {
  return (d.textured ? kFlagTextured : 0) |
          (d.textured && d.palette.present() ? kFlagPalettized : 0) |
          (d.fade_rgb ? kFlagFadeRgb : 0) | (d.alpha_test ? kFlagAlphaTest : 0) |
          (d.layout.colour == native::VertexLayout::kAbsent ? kFlagNoColour : 0) |
          (d.layout.uv == native::VertexLayout::kAbsent ? kFlagNoUv : 0) |
          (d.fog ? kFlagFog : 0) | (d.fx_add ? kFlagFxAdd : 0) |
          ((d.material == native::Material::kFxGrid ||
            d.material == native::Material::kMotionTrail || d.fade_rgb) &&
                   REXCVAR_GET(reduce_screen_flashes)
               ? kFlagCalmFx
               : 0) |
          (d.block != native::DrawCommand::kNoBlock ? kFlagLights : 0) | (d.see_through ? kFlagSeeThrough : 0) |
          (d.material == native::Material::kMotionTrail &&
                   native::spotter::Highlighting() ==
                       native::spotter::Highlight::kMotionTrails
               ? kFlagHighlight
               : 0);
}

VkPipeline BuildPipeline(const rex::ui::vulkan::VulkanDevice* device_, VkPipelineLayout layout,
                         VkRenderPass render_pass, const uint32_t* vs, size_t vs_size,
                         const uint32_t* fs, size_t fs_size,
                         const VkPipelineVertexInputStateCreateInfo& vertex_input,
                         VkPrimitiveTopology topology,
                         const VkPipelineColorBlendAttachmentState& blend_attachment,
                         VkCullModeFlags cull_mode = VK_CULL_MODE_NONE,
                         VkFrontFace front_face = VK_FRONT_FACE_COUNTER_CLOCKWISE,
                         const VkPipelineDepthStencilStateCreateInfo* depth_stencil = nullptr,
                         VkSampleCountFlagBits samples = VK_SAMPLE_COUNT_1_BIT,
                         bool alpha_to_coverage = false, bool soft_glow = false,
                         bool layer_depth_test = false, uint32_t known = 0) {
  const auto& dfn = device_->functions();
  const VkDevice device = device_->device();
  VkShaderModule vs_module = rex::ui::vulkan::util::CreateShaderModule(device_, vs, vs_size);
  VkShaderModule fs_module = rex::ui::vulkan::util::CreateShaderModule(device_, fs, fs_size);
  VkPipeline pipeline = VK_NULL_HANDLE;
  if (vs_module && fs_module) {
    VkPipelineShaderStageCreateInfo stages[2]{};
    stages[0].sType = VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO;
    stages[0].stage = VK_SHADER_STAGE_VERTEX_BIT;
    stages[0].module = vs_module;
    stages[0].pName = "main";
    stages[1].sType = VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO;
    stages[1].stage = VK_SHADER_STAGE_FRAGMENT_BIT;
    stages[1].module = fs_module;
    stages[1].pName = "main";
    // Smooth cut-outs (smooth_cutouts): the fragment shader's specialization
    // constant 0 turns its alpha-test discard into a coverage-shaped alpha, and
    // the multisample state turns that alpha into the pixel's samples.
    // Particle pipelines use the same constant ID for a different purpose.
    // Supply the exact flags so the driver can remove unused branches from
    // the fragment shader. Neither option changes the vertex shader.
    // Constant 1 (particles only): the low-res layer's own depth test
    // (particle.frag kLayerDepthTest).
    // Constant 2 (world meshes and sprites, simple.frag): the draw's flags.
    const uint32_t values[3] = {soft_glow ? kSoftGlowFlags : alpha_to_coverage ? VK_TRUE : 0u,
                                layer_depth_test ? VK_TRUE : VK_FALSE, known};
    // Each constant only where it has a value: a shader without it must not
    // be given one for another type.
    VkSpecializationMapEntry entries[3];
    uint32_t entry_count = 0;
    if (alpha_to_coverage || soft_glow) entries[entry_count++] = {0, 0, 4};
    if (layer_depth_test) entries[entry_count++] = {1, 4, 4};
    if (known) entries[entry_count++] = {2, 8, 4};
    const VkSpecializationInfo specialization{entry_count, entries, sizeof(values), values};
    if (entry_count) stages[1].pSpecializationInfo = &specialization;
    VkPipelineInputAssemblyStateCreateInfo input_assembly{
        VK_STRUCTURE_TYPE_PIPELINE_INPUT_ASSEMBLY_STATE_CREATE_INFO};
    input_assembly.topology = topology;
    VkPipelineViewportStateCreateInfo viewport{
        VK_STRUCTURE_TYPE_PIPELINE_VIEWPORT_STATE_CREATE_INFO};
    viewport.viewportCount = 1;
    viewport.scissorCount = 1;
    VkPipelineRasterizationStateCreateInfo raster{
        VK_STRUCTURE_TYPE_PIPELINE_RASTERIZATION_STATE_CREATE_INFO};
    raster.polygonMode = VK_POLYGON_MODE_FILL;
    raster.cullMode = cull_mode;
    raster.frontFace = front_face;  // see ToFacing
    raster.lineWidth = 1.0f;
    VkPipelineMultisampleStateCreateInfo multisample{
        VK_STRUCTURE_TYPE_PIPELINE_MULTISAMPLE_STATE_CREATE_INFO};
    // MSAA: the samples of the render pass's attachments. Plain
    // multisampling, like the Xbox's: coverage and depth per sample, the
    // pixel shader once per pixel (no sample shading).
    multisample.rasterizationSamples = samples;
    multisample.alphaToCoverageEnable = alpha_to_coverage ? VK_TRUE : VK_FALSE;
    VkPipelineColorBlendStateCreateInfo blend{
        VK_STRUCTURE_TYPE_PIPELINE_COLOR_BLEND_STATE_CREATE_INFO};
    blend.attachmentCount = 1;
    blend.pAttachments = &blend_attachment;
    // Viewport + scissor (any size); with a depth/stencil attachment also the
    // stencil reference and masks (set per draw, no pipeline per value).
    const VkDynamicState dynamic_states[] = {
        VK_DYNAMIC_STATE_VIEWPORT, VK_DYNAMIC_STATE_SCISSOR,
        VK_DYNAMIC_STATE_STENCIL_REFERENCE, VK_DYNAMIC_STATE_STENCIL_COMPARE_MASK,
        VK_DYNAMIC_STATE_STENCIL_WRITE_MASK};
    VkPipelineDynamicStateCreateInfo dynamic{VK_STRUCTURE_TYPE_PIPELINE_DYNAMIC_STATE_CREATE_INFO};
    dynamic.dynamicStateCount = depth_stencil ? 5 : 2;
    dynamic.pDynamicStates = dynamic_states;
    VkGraphicsPipelineCreateInfo info{VK_STRUCTURE_TYPE_GRAPHICS_PIPELINE_CREATE_INFO};
    info.stageCount = 2;
    info.pStages = stages;
    info.pVertexInputState = &vertex_input;
    info.pInputAssemblyState = &input_assembly;
    info.pViewportState = &viewport;
    info.pRasterizationState = &raster;
    info.pMultisampleState = &multisample;
    info.pDepthStencilState = depth_stencil;
    info.pColorBlendState = &blend;
    info.pDynamicState = &dynamic;
    info.layout = layout;
    info.renderPass = render_pass;
    if (dfn.vkCreateGraphicsPipelines(device, VK_NULL_HANDLE, 1, &info, nullptr, &pipeline) !=
        VK_SUCCESS) {
      pipeline = VK_NULL_HANDLE;
    }
  }
  // Modules are only needed while creating the pipeline.
  if (vs_module) {
    dfn.vkDestroyShaderModule(device, vs_module, nullptr);
  }
  if (fs_module) {
    dfn.vkDestroyShaderModule(device, fs_module, nullptr);
  }
  return pipeline;
}

constexpr VkColorComponentFlags kWriteAll = VK_COLOR_COMPONENT_R_BIT | VK_COLOR_COMPONENT_G_BIT |
                                            VK_COLOR_COMPONENT_B_BIT | VK_COLOR_COMPONENT_A_BIT;

}  // namespace

VkPipeline NativeRenderer::CreatePresentPipeline() {
  VkPipelineVertexInputStateCreateInfo no_vertices{
      VK_STRUCTURE_TYPE_PIPELINE_VERTEX_INPUT_STATE_CREATE_INFO};
  VkPipelineColorBlendAttachmentState no_blend{};
  no_blend.colorWriteMask = kWriteAll;
  return BuildPipeline(device_, present_layout_, present_pass_, kPresentVs, sizeof(kPresentVs),
                       kPresentFs, sizeof(kPresentFs), no_vertices,
                       VK_PRIMITIVE_TOPOLOGY_TRIANGLE_LIST, no_blend);
}

VkPipeline NativeRenderer::GetLayerCompositePipeline(VkSampleCountFlagBits samples) {
  VkPipeline& cached = layer_composite_pipelines_[samples == VK_SAMPLE_COUNT_8_BIT   ? 3
                                                  : samples == VK_SAMPLE_COUNT_4_BIT ? 2
                                                  : samples == VK_SAMPLE_COUNT_2_BIT ? 1
                                                                                     : 0];
  if (cached) return cached;
  VkPipelineVertexInputStateCreateInfo no_vertices{VK_STRUCTURE_TYPE_PIPELINE_VERTEX_INPUT_STATE_CREATE_INFO};
  // scene x T + C (particle_layer.frag): colour ONE x layer + SRC_ALPHA x
  // scene; the scene's alpha left as it is.
  VkPipelineColorBlendAttachmentState blend{};
  blend.colorWriteMask = VK_COLOR_COMPONENT_R_BIT | VK_COLOR_COMPONENT_G_BIT | VK_COLOR_COMPONENT_B_BIT;
  blend.blendEnable = VK_TRUE;
  blend.srcColorBlendFactor = VK_BLEND_FACTOR_ONE;
  blend.dstColorBlendFactor = VK_BLEND_FACTOR_SRC_ALPHA;
  blend.colorBlendOp = VK_BLEND_OP_ADD;
  blend.srcAlphaBlendFactor = VK_BLEND_FACTOR_ZERO;
  blend.dstAlphaBlendFactor = VK_BLEND_FACTOR_ONE;
  blend.alphaBlendOp = VK_BLEND_OP_ADD;
  VkPipelineDepthStencilStateCreateInfo no_depth{VK_STRUCTURE_TYPE_PIPELINE_DEPTH_STENCIL_STATE_CREATE_INFO};
  cached = BuildPipeline(device_, draw_layout_, render_targets_->render_pass(samples), kFullScreenVs,
                         sizeof(kFullScreenVs), kParticleLayerFs, sizeof(kParticleLayerFs), no_vertices,
                         VK_PRIMITIVE_TOPOLOGY_TRIANGLE_LIST, blend, VK_CULL_MODE_NONE,
                         VK_FRONT_FACE_COUNTER_CLOCKWISE, &no_depth, samples);
  if (!cached) REXLOG_ERROR("NativeRenderer: can't create the particle layer's pipeline");
  return cached;
}

VkPipeline NativeRenderer::GetPipeline(const native::DrawCommand& draw, bool has_depth,
                                       VkSampleCountFlagBits samples, bool soft_glow, bool layer, bool plain) {
  if (layer) samples = VK_SAMPLE_COUNT_1_BIT;  // the layer is 1x
  PipelineKey key = MakePipelineKey(draw, has_depth, samples);
  key.soft_glow = soft_glow;
  key.layer = layer;
  // SHADERS FOR EXACTLY THIS DRAW (simple.frag kKnownFlags, findings/73): most
  // of the world is this one material; without the parts a draw doesn't use
  // (above all the `discard`) it costs 1-4% less of the whole frame's GPU
  // time, up to 14% where cut-outs are rare.
  if (draw.material == native::Material::kSimple && !plain) {
    key.known = uint16_t(SimpleFlagsOf(draw) | uint32_t(draw.alpha_func & 7) << 11 | 1u << 15);
  }
  auto it = pipelines_.find(key);
  if (it != pipelines_.end()) {
    return it->second;
  }
  // First time: ready already (pipelines_ahead.h), or made now.
  if (pipelines_ahead_.running() && !plain) {
    native::PipelinesAhead::Key bytes;
    PipelineKey stored = key;
    if (stored.samples > 1) stored.samples = 2;
    if (stored.known) stored.alpha_to_coverage = 0;  // (worked out again from the flags: WantPipelinesAhead)
    std::memcpy(bytes.data(), &stored, sizeof(stored));
    pipelines_ahead_.Remember(bytes);
    std::memcpy(bytes.data(), &key, sizeof(key));
    VkPipeline ready = VK_NULL_HANDLE;
    if (pipelines_ahead_.Take(bytes, ready)) {
      ++pipelines_taken_;
      return pipelines_[key] = ready;
    }
  }
  const auto made_at = std::chrono::steady_clock::now();
  const VkPipeline pipeline = MakePipeline(key);
  pipelines_[key] = pipeline;  // a failure is cached too (not retried)
  const double ms = std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - made_at).count();
  ++pipelines_made_;
  pipelines_ms_ += ms;
  pipelines_worst_ms_ = std::max(pipelines_worst_ms_, ms);
  performance_report::NoteShaderBuilt(ms);
  return pipeline;
}

void NativeRenderer::WantPipelinesAhead() {
  const VkSampleCountFlagBits samples = render_targets_->GameSamples();  // what the game's 2x is drawn with
  const bool smooth = REXCVAR_GET(smooth_cutouts) != 0;
  const int settings = int(samples) << 1 | int(smooth);
  if (settings == pipelines_ahead_for_) return;
  pipelines_ahead_for_ = settings;
  std::vector<native::PipelinesAhead::Key> wanted = pipelines_ahead_.Stored();
  for (native::PipelinesAhead::Key& bytes : wanted) {
    PipelineKey key;
    std::memcpy(&key, bytes.data(), sizeof(key));
    if (key.samples > 1) key.samples = uint8_t(samples);
    // The same rule as MakePipelineKey's, read from the flags compiled in
    // (alpha test on, compare function 4 "greater", nothing blended).
    if ((key.known & kFlagAlphaTest) && (key.known >> 11 & 7) == 4 && !key.blend_enable) key.alpha_to_coverage = 1;
    if (key.samples == 1 || !smooth) key.alpha_to_coverage = 0;
    std::memcpy(bytes.data(), &key, sizeof(key));
  }
  pipelines_ahead_.Want(wanted);
}

VkPipeline NativeRenderer::MakePipeline(const PipelineKey& key) const {
  const auto material = native::Material(key.material);
  const auto samples = VkSampleCountFlagBits(key.samples);
  // Vertex layout (frame.h): the game's own, for meshes and immediate
  // geometry alike. A component the vertex lacks still gets an attribute
  // (Vulkan wants every shader input fed) reading offset 0; the shader is
  // told to ignore it (kFlagNoColour / kFlagNoUv, kLitNo*). Each material
  // gets only the attributes its vertex shader reads:
  //   location 0 position, 1 colour, 2 uv, 3 normal, 4 binormal, 5 tangent.
  auto offset_or_zero = [](uint8_t offset) {
    return offset == native::VertexLayout::kAbsent ? 0u : uint32_t(offset);
  };
  VkVertexInputBindingDescription vertex_binding{0, key.stride, VK_VERTEX_INPUT_RATE_VERTEX};
  const VkVertexInputAttributeDescription all_attributes[6] = {
      {0, 0, VK_FORMAT_R32G32B32_SFLOAT, 0},
      // D3DCOLOR after the 32-bit byte swap: bytes B, G, R, A.
      {1, 0, VK_FORMAT_B8G8R8A8_UNORM, offset_or_zero(key.colour_offset)},
      {2, 0, VK_FORMAT_R32G32_SFLOAT, offset_or_zero(key.uv_offset)},
      {3, 0, VK_FORMAT_R32G32B32_SFLOAT, offset_or_zero(key.normal_offset)},
      {4, 0, VK_FORMAT_R32G32B32_SFLOAT, offset_or_zero(key.binormal_offset)},
      {5, 0, VK_FORMAT_R32G32B32_SFLOAT, offset_or_zero(key.tangent_offset)},
  };
  VkVertexInputAttributeDescription attributes[6];
  uint32_t attribute_count = 0;
  auto use = [&](std::initializer_list<uint32_t> locations) {
    for (uint32_t location : locations) {
      attributes[attribute_count++] = all_attributes[location];
    }
  };
  const uint32_t* vs = kSimpleVs;
  const uint32_t* fs = kSimpleFs;
  size_t vs_size = sizeof(kSimpleVs), fs_size = sizeof(kSimpleFs);
  switch (material) {
    case native::Material::kSimple:
    case native::Material::kMotionTrail:  // the same shaders (guest.h)
      use({0, 1, 2});
      break;
    case native::Material::kBink:
      use({0, 1, 2});
      vs = kBinkVs, vs_size = sizeof(kBinkVs), fs = kBinkFs, fs_size = sizeof(kBinkFs);
      break;
    case native::Material::kLitSimple:
      use({0, 2, 3});
      vs = kLitVs, vs_size = sizeof(kLitVs), fs = kLitFs, fs_size = sizeof(kLitFs);
      break;
    case native::Material::kCharacter:
      use({0, 2, 3, 4, 5});
      vs = kCharacterVs, vs_size = sizeof(kCharacterVs);
      fs = kCharacterFs, fs_size = sizeof(kCharacterFs);
      break;
    case native::Material::kShadow:
      use({0, 1});
      vs = kShadowVs, vs_size = sizeof(kShadowVs), fs = kShadowFs, fs_size = sizeof(kShadowFs);
      break;
    case native::Material::kReflect:
      use({0, 1, 2, 3});
      vs = kReflectVs, vs_size = sizeof(kReflectVs);
      fs = kReflectFs, fs_size = sizeof(kReflectFs);
      break;
    case native::Material::kParticle:
      use({0, 1, 2});
      vs = kParticleVs, vs_size = sizeof(kParticleVs);
      fs = kParticleFs, fs_size = sizeof(kParticleFs);
      break;
    case native::Material::kWater:
      use({0, 1, 2});
      vs = kWaterVs, vs_size = sizeof(kWaterVs), fs = kWaterFs, fs_size = sizeof(kWaterFs);
      break;
    case native::Material::kDof:
      use({0, 2});
      vs = kDofVs, vs_size = sizeof(kDofVs), fs = kDofFs, fs_size = sizeof(kDofFs);
      break;
    case native::Material::kFxGrid:
      // The simple vertex shader (the game's fxgridvp does the same).
      use({0, 1, 2});
      fs = kFxGridFs, fs_size = sizeof(kFxGridFs);
      break;
    case native::Material::kBumpMega:
      use({0, 1, 2, 3, 4, 5});
      vs = kBumpMegaVs, vs_size = sizeof(kBumpMegaVs);
      fs = kBumpMegaFs, fs_size = sizeof(kBumpMegaFs);
      break;
  }
  VkPipelineVertexInputStateCreateInfo vertex_input{
      VK_STRUCTURE_TYPE_PIPELINE_VERTEX_INPUT_STATE_CREATE_INFO};
  vertex_input.vertexBindingDescriptionCount = 1;
  vertex_input.pVertexBindingDescriptions = &vertex_binding;
  vertex_input.vertexAttributeDescriptionCount = attribute_count;
  vertex_input.pVertexAttributeDescriptions = attributes;
  // Blending as the game's material set it (D3D9-style: the same factors for
  // colour and alpha), and the colour write mask (Vulkan's R/G/B/A bits are
  // the same as ours).
  VkPipelineColorBlendAttachmentState blend{};
  blend.colorWriteMask = key.colour_mask;
  if (key.blend_enable) {
    blend.blendEnable = VK_TRUE;
    blend.srcColorBlendFactor = blend.srcAlphaBlendFactor = ToBlendFactor(key.blend_src);
    blend.dstColorBlendFactor = blend.dstAlphaBlendFactor = ToBlendFactor(key.blend_dst);
    blend.colorBlendOp = blend.alphaBlendOp = ToBlendOp(key.blend_op);
  }
  if (key.layer) {
    // LOW-RES PARTICLES: the colour blends as the game's (it builds C, the
    // light added); the layer's alpha is T, how much of the scene shows:
    // an "over" sprite multiplies it by 1 - its alpha, an additive one
    // leaves it (particle_layer.frag). Alpha always written (T), whatever
    // the game's mask says about the scene's alpha.
    blend.srcAlphaBlendFactor = VK_BLEND_FACTOR_ZERO;
    blend.dstAlphaBlendFactor =
        key.blend_dst == 7 ? VK_BLEND_FACTOR_ONE_MINUS_SRC_ALPHA : VK_BLEND_FACTOR_ONE;
    blend.alphaBlendOp = VK_BLEND_OP_ADD;
    blend.colorWriteMask = (key.colour_mask & 7u) | VK_COLOR_COMPONENT_A_BIT;
  }
  // Depth: the game's test / write / compare function (already reversed for
  // its flipped viewport, guest.h). Stencil: not yet.
  VkPipelineDepthStencilStateCreateInfo depth{
      VK_STRUCTURE_TYPE_PIPELINE_DEPTH_STENCIL_STATE_CREATE_INFO};
  depth.depthTestEnable = key.depth_test;
  depth.depthWriteEnable = key.depth_write;
  depth.depthCompareOp = VkCompareOp(key.depth_func);
  // Stencil: compare and ops baked in (Xbox and Vulkan number them the same);
  // reference and masks are dynamic (BuildPipeline), set per draw.
  depth.stencilTestEnable = key.stencil_enable;
  auto stencil_face = [](const uint8_t s[4]) {
    VkStencilOpState face{};
    face.compareOp = VkCompareOp(s[0]);
    face.failOp = VkStencilOp(s[1]);
    face.depthFailOp = VkStencilOp(s[2]);
    face.passOp = VkStencilOp(s[3]);
    face.compareMask = face.writeMask = 0xFF;
    return face;
  };
  depth.front = stencil_face(key.stencil_front);
  depth.back = stencil_face(key.stencil_back);
  if (key.layer) {
    // The layer's depth is a scratch image: no test (the sprite's soft edge
    // already fades it to nothing behind the scene: LayerEligible).
    depth.depthTestEnable = depth.depthWriteEnable = depth.stencilTestEnable = VK_FALSE;
  }
  VkPipeline pipeline =
      BuildPipeline(device_, draw_layout_, render_targets_->render_pass(samples), vs, vs_size,
                    fs, fs_size, vertex_input, ToTopology(native::Topology(key.topology)), blend,
                    ToFacing(key.cull).cull, ToFacing(key.cull).front, &depth, samples,
                    key.alpha_to_coverage != 0, key.soft_glow != 0, key.layer != 0, key.known);
  if (!pipeline) {
    REXLOG_ERROR("NativeRenderer: can't create a pipeline (material {}, stride {})", key.material,
                 key.stride);
  }
  return pipeline;
}

VkSampler NativeRenderer::GetSampler(const native::SamplerState& game_state) {
  // TEXTURE SHARPNESS (the texture_sharpness setting, docs/findings/36):
  // mipmapped textures pick a more detailed mip level than the game asks, by
  // a mip level bias of -0.5 (Sharper) or -1 (Sharpest), in the fetch
  // constant's units (1/32 of a level). Only filtered, mipmapped samplers:
  // palettized textures and the depth copies are read one texel at a time
  // (Unfiltered) and the UI's "base map" ones have a single level. The game
  // already asks for 16x anisotropic filtering on its mipmapped world
  // textures (findings/36), the most a GPU offers, so this is the step left.
  native::SamplerState state = game_state;
  if (state.mip != 0 && state.min_linear) {
    const int setting = std::clamp(int(REXCVAR_GET(texture_sharpness)), 0, 2);
    state.lod_bias = int16_t(state.lod_bias - setting * 16);
  }
  // TEXTURE FILTERING (the texture_filtering setting, findings/73).
  state.anisotropy = std::min<decltype(state.anisotropy)>(state.anisotropy, std::clamp(REXCVAR_GET(texture_filtering), 1, 16));
  // Everything the sampler depends on, packed into one key.
  const uint64_t key = uint64_t(state.address_u & 7) | uint64_t(state.address_v & 7) << 3 |
                       uint64_t(state.linear) << 6 | uint64_t(state.min_linear) << 7 |
                       uint64_t(state.mip & 3) << 8 | uint64_t(state.anisotropy & 31) << 10 |
                       uint64_t(state.min_level & 15) << 15 |
                       uint64_t(uint16_t(state.lod_bias)) << 19;
  SamplerSlot& slot = sampler_slots_[(key * 0x9E3779B97F4A7C15ull) >> 58];
  if (slot.key == key) {
    return slot.sampler;
  }
  auto it = samplers_.find(key);
  if (it != samplers_.end()) {
    slot = {key, it->second};
    return it->second;
  }
  // As the emulator builds its samplers (the SDK's VulkanTextureCache::
  // UseSampler), from the game's fetch constant (frame.h, SamplerState).
  const VulkanDevice::Properties& props = device_->properties();
  VkSamplerCreateInfo info{VK_STRUCTURE_TYPE_SAMPLER_CREATE_INFO};
  info.magFilter = state.linear ? VK_FILTER_LINEAR : VK_FILTER_NEAREST;
  info.minFilter = state.min_linear ? VK_FILTER_LINEAR : VK_FILTER_NEAREST;
  info.mipmapMode = state.mip == 2 ? VK_SAMPLER_MIPMAP_MODE_LINEAR : VK_SAMPLER_MIPMAP_MODE_NEAREST;
  info.addressModeU = ToAddressMode(state.address_u);
  info.addressModeV = ToAddressMode(state.address_v);
  info.addressModeW = VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_EDGE;
  info.borderColor = VK_BORDER_COLOR_FLOAT_TRANSPARENT_BLACK;
  // Mip levels (docs/findings/17): from the most detailed one allowed on,
  // as far as the image has them; "base map" = that one level only.
  info.minLod = float(state.min_level);
  info.maxLod = state.mip == 0 ? info.minLod + 0.25f : VK_LOD_CLAMP_NONE;
  info.mipLodBias = std::clamp(float(state.lod_bias) / 32.0f, -max_lod_bias_, max_lod_bias_);
  // Anisotropic filtering: the 3D world asks for 16 samples along slanted
  // surfaces (keeps the ground sharp at shallow angles), where the GPU can.
  if (state.anisotropy >= 1 && props.samplerAnisotropy) {
    info.anisotropyEnable = VK_TRUE;
    info.maxAnisotropy = std::min(float(state.anisotropy), props.maxSamplerAnisotropy);
  }
  VkSampler sampler = VK_NULL_HANDLE;
  device_->functions().vkCreateSampler(device_->device(), &info, nullptr, &sampler);
  samplers_[key] = sampler;
  slot = {key, sampler};
  return sampler;
}

bool NativeRenderer::CreateFrameImage(uint32_t width, uint32_t height) {
  const VulkanDevice::Functions& dfn = device_->functions();
  VkImageCreateInfo image_info{VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO};
  image_info.imageType = VK_IMAGE_TYPE_2D;
  image_info.format = kFrameFormat;
  image_info.extent = {width, height, 1};
  image_info.mipLevels = 1;
  image_info.arrayLayers = 1;
  image_info.samples = VK_SAMPLE_COUNT_1_BIT;
  image_info.tiling = VK_IMAGE_TILING_OPTIMAL;
  // TRANSFER_SRC: room for reading frames back later (captures, A/B diffs).
  image_info.usage = VK_IMAGE_USAGE_SAMPLED_BIT | VK_IMAGE_USAGE_TRANSFER_DST_BIT |
                     VK_IMAGE_USAGE_TRANSFER_SRC_BIT;
  image_info.sharingMode = VK_SHARING_MODE_EXCLUSIVE;
  image_info.initialLayout = VK_IMAGE_LAYOUT_UNDEFINED;
  if (!rex::ui::vulkan::util::CreateDedicatedAllocationImage(
          device_, image_info, rex::ui::vulkan::util::MemoryPurpose::kDeviceLocal, frame_image_,
          frame_memory_)) {
    return false;
  }
  VkImageViewCreateInfo view_info{VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO};
  view_info.image = frame_image_;
  view_info.viewType = VK_IMAGE_VIEW_TYPE_2D;
  view_info.format = kFrameFormat;
  view_info.subresourceRange = rex::ui::vulkan::util::InitializeSubresourceRange();
  if (dfn.vkCreateImageView(device_->device(), &view_info, nullptr, &frame_view_) !=
      VK_SUCCESS) {
    return false;
  }
  frame_width_ = width;
  frame_height_ = height;
  frame_layout_ = VK_IMAGE_LAYOUT_UNDEFINED;  // starts black (RecordPasses)
  return true;
}

void NativeRenderer::DestroyFrameImage() {
  using rex::ui::vulkan::util::DestroyAndNullHandle;
  const VulkanDevice::Functions& dfn = device_->functions();
  const VkDevice device = device_->device();
  DestroyAndNullHandle(dfn.vkDestroyImageView, device, frame_view_);
  DestroyAndNullHandle(dfn.vkDestroyImage, device, frame_image_);
  DestroyAndNullHandle(dfn.vkFreeMemory, device, frame_memory_);
  frame_width_ = frame_height_ = 0;
}

bool NativeRenderer::ResizeFrameImage(uint32_t width, uint32_t height) {
  // Rare (the Render Resolution setting changed): wait for all our work,
  // which may still sample the old image through present_sets_.
  tracker_->AwaitAllSubmissionsCompletion();
  DestroyFrameImage();
  if (!CreateFrameImage(width, height)) {
    REXLOG_ERROR("NativeRenderer: can't create a {}x{} frame image", width, height);
    return false;
  }
  present_views_.fill(VK_NULL_HANDLE);  // (the old view is gone: write the sets again)
  REXLOG_INFO("NativeRenderer: render resolution {}x{}", width, height);
  return true;
}

VkFramebuffer NativeRenderer::GetPresentFramebuffer(uint64_t image_version,
                                                    VkImageView image_view) {
  for (const PresentFramebuffer& fb : present_framebuffers_) {
    if (fb.image_version == image_version && fb.view == image_view &&
        fb.width == out_width_ && fb.height == out_height_) {
      return fb.framebuffer;
    }
  }
  const VulkanDevice::Functions& dfn = device_->functions();
  // The presenter keeps at most this many guest-output images alive; if we
  // have more, the oldest one's image is gone: drop its framebuffer (after
  // the GPU is done with our last use of it).
  if (present_framebuffers_.size() >= VulkanPresenter::kMaxActiveGuestOutputImageVersions) {
    auto oldest = std::min_element(
        present_framebuffers_.begin(), present_framebuffers_.end(),
        [](const auto& a, const auto& b) { return a.image_version < b.image_version; });
    {
      CostTimer wait(cost_.gpu_wait_ms);
      tracker_->AwaitSubmissionCompletion(oldest->last_submission);
    }
    dfn.vkDestroyFramebuffer(device_->device(), oldest->framebuffer, nullptr);
    present_framebuffers_.erase(oldest);
  }
  VkFramebufferCreateInfo info{VK_STRUCTURE_TYPE_FRAMEBUFFER_CREATE_INFO};
  info.renderPass = present_pass_;
  info.attachmentCount = 1;
  info.pAttachments = &image_view;
  info.width = out_width_;
  info.height = out_height_;
  info.layers = 1;
  VkFramebuffer framebuffer = VK_NULL_HANDLE;
  if (dfn.vkCreateFramebuffer(device_->device(), &info, nullptr, &framebuffer) != VK_SUCCESS) {
    return VK_NULL_HANDLE;
  }
  present_framebuffers_.push_back(
      {image_version, image_view, framebuffer, 0, out_width_, out_height_});
  return framebuffer;
}

void NativeRenderer::ForgetPresentFramebuffers() {
  if (present_framebuffers_.empty()) {
    return;
  }
  // Rare (a window opens or closes, or F9): simply wait for all our work.
  tracker_->AwaitAllSubmissionsCompletion();
  for (PresentFramebuffer& fb : present_framebuffers_) {
    device_->functions().vkDestroyFramebuffer(device_->device(), fb.framebuffer, nullptr);
  }
  present_framebuffers_.clear();
}

// -----------------------------------------------------------------------------
// Per frame
// -----------------------------------------------------------------------------

void NativeRenderer::SetShowNative(bool show) {
  show_native_.store(show, std::memory_order_relaxed);
  // Tell the emulated GPU whether it may still refresh the main window
  // (SDK patch 0004). When switching back it simply takes over at its next
  // swap. In dual mode the main window stays emulated whatever F9 says.
  presenter_->SetGuestOutputExternal(show && !window_presenter_.load(std::memory_order_relaxed));
  REXLOG_INFO("NativeRenderer: showing the {} picture (Tools menu switches)",
              show ? "native" : "emulated");
  UpdateEmulatedDrawing();
  AnnouncePicture();
}

bool NativeRenderer::emulated_only() const { return REXCVAR_GET(emulated_only); }

void NativeRenderer::AnnouncePicture() {
  // The on-screen message (overlay_banner.h): which picture the MAIN window
  // shows now, and what the other renderer is doing meanwhile.
  if (window_presenter_.load(std::memory_order_relaxed)) {
    overlay_banner::Show("DUAL MODE", "this window: emulated (Xbox 360 GPU)   second window: "
                                      "native (Vulkan)   F1 Tools closes it");
  } else if (emulated_only()) {
    overlay_banner::Show("EMULATED ONLY", "Xbox 360 GPU emulation; native renderer off");
  } else {
    // Who switches: the Tools button, plus the key its checkbox gave back
    // (ui/tools_menu.cpp, quick key: usually F9).
    const std::string key = rex::cvar::GetFlagByName("bind_renderer");
    const std::string switches = key.empty() ? "   F1 Tools switches" : "   " + key + " or F1 Tools switches";
    if (show_native()) {
      // The default session (no emulated GPU): one picture, nothing to
      // announce (the banner used to greet every launch).
      if (command_ring::Wanted()) return;
      overlay_banner::Show("NATIVE (Vulkan)",
                           std::string(REXCVAR_GET(native_only)
                                           ? "native only: the emulated GPU is off"
                                           : "the emulated GPU still draws in the background") +
                               switches);
    } else {
      overlay_banner::Show("EMULATED (Xbox 360 GPU)", "native renderer idle" + switches);
    }
  }
}

void NativeRenderer::UpdateEmulatedDrawing() {
  if (!REXCVAR_GET(native_only)) {
    // Native only can be switched OFF while the game runs (the Options
    // screen, options/options_settings.cpp): the emulated GPU draws again.
    if (rex::cvar::GetFlagByName("skip_draws") == "true") {
      rex::cvar::SetFlagByName("skip_draws", "false");
      REXLOG_INFO("NativeRenderer: emulated GPU drawing ON (native only switched off)");
    }
    d3d_draw_skip::SetEmulatedIdle(false);
    return;
  }
  // Off exactly when the emulated picture is on no screen: main window on
  // native and no native window (dual mode shows the emulated one).
  const bool skip = show_native() && !window_presenter_.load(std::memory_order_relaxed);
  // A GPU-plugin flag (loaded at runtime, not linkable): set by name, like
  // ab_capture's readback_resolve. Hot-reloadable: read at every draw.
  if (!rex::cvar::SetFlagByName("skip_draws", skip ? "true" : "false")) {
    REXLOG_WARN("NativeRenderer: --native_only needs SDK patch 0009 (GPU flag skip_draws)");
    d3d_draw_skip::SetEmulatedIdle(false);
    return;
  }
  // The game's D3D draws build no GPU commands while nothing draws them
  // (native/d3d_draw_skip.h).
  d3d_draw_skip::SetEmulatedIdle(skip);
  REXLOG_INFO("NativeRenderer: emulated GPU drawing {} (--native_only)",
              skip ? "OFF: only our renderer draws" : "ON");
}

void NativeRenderer::UpdateEmulatedFrameRate(bool native_drawn) {
  // Every frame unless our renderer draws too (see emulated_draw_every), and
  // always while a photo / A/B capture is under way.
  int32_t every = native_drawn ? REXCVAR_GET(emulated_draw_every) : 1;
  if (native::ab_capture::CaptureUnderway()) {
    every = 1;
  }
  // A GPU-plugin flag (SDK patch 0013), set by name like skip_draws; only
  // when it changes (setting a flag isn't free, this runs every frame).
  if (rex::cvar::Query<int32_t>("draw_every_nth_frame") == every) {
    return;
  }
  if (!rex::cvar::SetFlagByName("draw_every_nth_frame", std::to_string(every))) {
    static bool warned = false;
    if (!warned) {
      warned = true;
      REXLOG_WARN("NativeRenderer: --emulated_draw_every needs SDK patch 0013 (GPU flag "
                  "draw_every_nth_frame)");
    }
    return;
  }
  REXLOG_INFO("NativeRenderer: the emulated GPU draws 1 frame in {} (--emulated_draw_every)",
              every);
}

void NativeRenderer::SetWindowPresenter(rex::ui::Presenter* presenter) {
  // The native window's presenter comes from the same Vulkan provider as the
  // main one (same device), so it's a VulkanPresenter too.
  auto* vulkan_presenter = dynamic_cast<VulkanPresenter*>(presenter);
  if (presenter && !vulkan_presenter) {
    REXLOG_WARN("NativeRenderer: the native window's presenter isn't a Vulkan one");
    return;
  }
  window_presenter_.store(vulkan_presenter, std::memory_order_relaxed);
  // Open: the main window goes (back) to the emulated picture. Closed: the
  // main window shows what F9 had chosen.
  presenter_->SetGuestOutputExternal(!vulkan_presenter && show_native());
  if (vulkan_presenter) {
    REXLOG_INFO("NativeRenderer: dual mode: our picture in the native window, the emulated "
                "one in the main window");
  } else {
    REXLOG_INFO("NativeRenderer: native window closed: the main window shows the {} picture",
                show_native() ? "native" : "emulated");
  }
  UpdateEmulatedDrawing();
  AnnouncePicture();
}

namespace native {
namespace {
std::atomic<bool> g_main_window_native{false};
}  // namespace
bool MainWindowShowsNative() { return g_main_window_native.load(std::memory_order_relaxed); }
}  // namespace native

void NativeRenderer::OnFrameEnd() {
  // RECORD THREAD (native_renderer.h): the previous frame's second half must
  // be done before anything it reads changes (sizes, scale, framebuffers,
  // the caches' next frame).
  FinishRecordedFrame();
  // Where our picture goes this frame (native_renderer.h, DUAL MODE): the
  // native window, else the main window if F9 chose ours, else nowhere.
  VulkanPresenter* target = window_presenter_.load(std::memory_order_relaxed);
  if (!target && show_native()) {
    target = presenter_;
  }
  // How often the emulated GPU draws from the next frame on.
  UpdateEmulatedFrameRate(target != nullptr);
  // Take what the game just drew; record the next frame only while our
  // picture is on screen somewhere.
  native::recorder::TakeFrame(frame_, target != nullptr);
  native::g_main_window_native.store(target != nullptr && target == presenter_, std::memory_order_relaxed);
  if (!target) {
    widescreen::Update(false);  // the emulated picture: the game's 16:9
    // F10 photos of the emulated picture (ab_capture.h).
    native::ab_capture::WhileEmulatedShown(presenter_);
    return;
  }
  const CostClock::time_point start = CostClock::now();
  if (target != last_target_) {
    ForgetPresentFramebuffers();  // they were the other presenter's
    last_target_ = target;
  }
  // This frame's render scale (the Render Resolution setting) and picture size.
  frame_scale_ = native::RenderScaleSetting();
  // WIDESCREEN (widescreen.h): the shape this frame was drawn with (the
  // game's camera and menus used it), then the next frame's from the window.
  // Only while our picture is the only one drawn (the main window, native
  // only, no dual window): the emulated picture is always 16:9.
  const bool wide_allowed = target == presenter_ && REXCVAR_GET(native_only) &&
                            !window_presenter_.load(std::memory_order_relaxed);
  frame_wide_ = widescreen::Update(wide_allowed) / widescreen::kGameAspect;
  out_width_ = uint32_t(native::ScaleSize(int32_t(kWidth), frame_scale_ * frame_wide_));
  out_height_ = uint32_t(native::ScaleSize(int32_t(kHeight), frame_scale_));
  UpdateCutsceneSides();
  if (pipelines_ahead_.running()) WantPipelinesAhead();  // (only does something after a settings change)
  // From here on everything reads pass_frame_; the recorder refills frame_'s
  // storage (the frame before last) during the game's next frame.
  std::swap(frame_, pass_frame_);
  BeginSlot();
  // 1st half (PrepareFrame): it may read the game's memory. Here, or on the
  // record thread too if nothing it would have to read can change meanwhile.
  prepare_here_ = !PrepareCanWait();
  ++(prepare_here_ ? prepared_here_ : prepared_there_);
  if (prepare_here_ && !PrepareFrame()) {
    LogCost(MsSince(start));
    return;
  }
  // 2nd half: on the record thread, unless switched off or an F10 photo /
  // A/B capture wants this very frame right after its present (ab_capture.h).
  if (!REXCVAR_GET(native_record_thread) || native::ab_capture::NeedsSameFrame()) {
    RefreshAndSubmit(target);
    LogCost(MsSince(start));
    // F10 photos and the debug --debug_native_ab_ms: this frame from both
    // renderers (ours captured from whichever presenter got it).
    native::ab_capture::AfterPresent(target, *texture_cache_, gamma_ramp_, pass_frame_,
                                     &MaterialName);
    DumpDrawListEveryFrame(pass_frame_, *texture_cache_, &MaterialName);
    for (const std::string& gap : pass_gaps_) native::scan::NewGap(gap);
    pass_gaps_.clear();
    return;
  }
  job_target_ = target;
  job_main_ms_ = MsSince(start);
  job_deferred_ = true;
  {
    std::lock_guard<std::mutex> lock(record_mutex_);
    record_job_ = true;
  }
  record_cv_.notify_all();
  WaitForTheGpu();
  next_started_ = CostClock::now();
}

// FRESH INPUT. Up to three frames can be on their way (kFramesInFlight): one
// the GPU draws, the others queued behind it. A GPU that's faster than the
// game never has a queue. One that isn't fills it, and then the game waits in
// PrepareFrame, with the NEXT frame already worked out from a controller read
// long before: at 18 ms a frame the picture answers a button some 50 ms and
// more after the press, and 50 fps feels like 20 (issue #42, a GeForce 920M:
// 5-11 ms of each frame spent waiting there). The waiting has to be done
// anyway; done here, before the next frame starts, the game reads the
// controller after it. The GPU always has this frame to work on meanwhile,
// so it never runs dry and the frame rate stays the same.
void NativeRenderer::WaitForTheGpu() {
  if (!REXCVAR_GET(native_fresh_input)) return;
  // The frame before the one just handed over. Has the GPU finished it?
  const uint64_t last = slots_[(slot_index_ + kFramesInFlight - 1) % kFramesInFlight].submission;
  if (last <= completed_at_prepare_) return;
  const CostClock::time_point start = CostClock::now();
  // The fences belong to whichever thread is at work (the tracker has no
  // lock): the record thread first finishes handing this frame to the GPU.
  {
    std::unique_lock<std::mutex> lock(record_mutex_);
    record_cv_.wait(lock, [this] { return !record_job_; });
  }
  const CostClock::time_point gpu = CostClock::now();
  tracker_->AwaitSubmissionCompletion(last);
  NoteAnswer(slots_[(slot_index_ + kFramesInFlight - 1) % kFramesInFlight], MsSince(gpu));
  performance_report::NoteGpuWait(MsSince(gpu));
  cost_.early_wait_ms += MsSince(start);
}

void NativeRenderer::NoteAnswer(const FrameSlot& slot, double waited_ms) {
  // (No wait = it was done some time before: unknown when.)
  if (waited_ms < 0.2 || slot.started == CostClock::time_point{}) return;
  cost_.answer_ms += MsSince(slot.started);
  ++cost_.answers;
}

void NativeRenderer::RefreshAndSubmit(VulkanPresenter* target) {
  // The presenter picks one of its guest-output images (of that size) and
  // calls us back right away, on this thread; we must submit before
  // returning. It may skip the callback (no active output, a failed
  // refresh): the prepared uploads still go to the GPU (SubmitPrepared).
  target->RefreshGuestOutput(
      out_width_, out_height_, out_width_, out_height_, [this](rex::ui::Presenter::GuestOutputRefreshContext& context) {
        return RecordAndSubmit(
            static_cast<VulkanPresenter::VulkanGuestOutputRefreshContext&>(context));
      });
  if (!scene_.submitted) {
    SubmitPrepared();
  }
}

void NativeRenderer::RecordThreadMain() {
#if defined(__linux__)
  pthread_setname_np(pthread_self(), "Native Record");  // (15 letters at most)
#endif
  std::unique_lock<std::mutex> lock(record_mutex_);
  for (;;) {
    record_cv_.wait(lock, [this] { return record_job_ || record_quit_; });
    if (record_quit_ && !record_job_) {
      return;
    }
    lock.unlock();
    const CostClock::time_point start = CostClock::now();
    if (prepare_here_ || PrepareFrame()) RefreshAndSubmit(job_target_);
    const double ms = MsSince(start);
    lock.lock();
    job_thread_ms_ = ms;
    record_job_ = false;
    record_cv_.notify_all();
  }
}

void NativeRenderer::FinishRecordedFrame() {
  if (!job_deferred_) {
    return;
  }
  double thread_ms;
  {
    std::unique_lock<std::mutex> lock(record_mutex_);
    record_cv_.wait(lock, [this] { return !record_job_; });
    thread_ms = job_thread_ms_;
  }
  job_deferred_ = false;
  LogCost(job_main_ms_, thread_ms);
  native::ab_capture::AfterPresent(job_target_, *texture_cache_, gamma_ramp_, pass_frame_,
                                   &MaterialName);
  DumpDrawListEveryFrame(pass_frame_, *texture_cache_, &MaterialName);
  for (const std::string& gap : pass_gaps_) native::scan::NewGap(gap);
  pass_gaps_.clear();
}

// --debug_draw_list_dir: every frame's draw list, named by the wall clock
// (HH-MM-SS-mmm), to compare one frame with the next (the orb blink hunt,
// 2026-12-04).
namespace {
void DumpDrawListEveryFrame(const native::Frame& frame, const native::TextureCache& textures,
                            const char* (*name)(native::Material)) {
  const std::string& dir = REXCVAR_GET(debug_draw_list_dir);
  if (dir.empty()) return;
  const auto now = std::chrono::system_clock::now();
  const std::time_t t = std::chrono::system_clock::to_time_t(now);
  const int ms = int(std::chrono::duration_cast<std::chrono::milliseconds>(now.time_since_epoch()).count() % 1000);
  std::tm tm{};
#ifdef _WIN32
  localtime_s(&tm, &t);  // Windows: same job, arguments the other way round
#else
  localtime_r(&t, &tm);
#endif
  char file[64];
  std::snprintf(file, sizeof(file), "draws_%02d-%02d-%02d-%03d.txt", tm.tm_hour, tm.tm_min, tm.tm_sec, ms);
  std::error_code ec;
  std::filesystem::create_directories(dir, ec);
  native::ab_capture::WriteDrawList(frame, std::filesystem::path(dir) / file, name, textures);
}
}  // namespace

void NativeRenderer::LogCost(double frame_ms, double thread_ms) {
  cost_.total_ms += frame_ms;
  cost_.thread_ms += thread_ms;
  cost_.worst_ms = std::max(cost_.worst_ms, frame_ms);
  if (++cost_.frames < kCostFrames) {
    return;
  }
  // The per-draw lookups' ticks (TickTimer) join the ms sums.
  cost_.textures_ms += TicksToMs(cost_.texture_ticks);
  cost_.buffers_ms += TicksToMs(cost_.buffer_ticks);
  const double n = cost_.frames;
  const double rest =
      cost_.total_ms - cost_.gpu_wait_ms - cost_.textures_ms - cost_.buffers_ms;
  if (cost_.answers > cost_.frames / 4) {
    REXLOG_INFO("NativeRenderer: the GPU is slower than the game: {:.1f} ms from a frame's start (the controller is "
                "read) to its finished picture; waited {:.1f} ms per frame before the start (native_fresh_input), "
                "{:.1f} ms after",
                cost_.answer_ms / cost_.answers, cost_.early_wait_ms / n, cost_.gpu_wait_ms / n);
  }
  REXLOG_INFO("NativeRenderer: last {} frames, on the game's main thread: {:.2f} ms per frame "
              "(waiting for the GPU {:.2f}, textures {:.2f}, mesh buffers {:.2f}, the rest "
              "{:.2f}), worst frame {:.1f} ms; on the record thread {:.2f} ms per frame",
              cost_.frames, cost_.total_ms / n, cost_.gpu_wait_ms / n, cost_.textures_ms / n,
              cost_.buffers_ms / n, rest / n, cost_.worst_ms, cost_.thread_ms / n);
  // How the texture checks went (texture_cache.h, "when it re-uploads"):
  // "unchanged" ones cost no hash thanks to the write watch.
  // The frame plan (frame_plan.h): what was left of the game's copies and draws.
  const native::FramePlan::Stats plan = plan_.TakeStats();
  if (const double frames = double(plan.frames); frames > 0) {
    REXLOG_INFO("NativeRenderer: frame plan (level {}), per frame: {:.1f} copies made ({:.1f} of them in part, {:.2f} "
                "pictures' worth of pixels), {:.1f} shared instead of copied, {:.1f} strips joined, {:.1f} repeats and "
                "{:.1f} unread copies skipped, {:.1f} draws skipped",
                REXCVAR_GET(native_frame_plan), double(plan.copies_run) / frames, double(plan.copies_partial) / frames,
                plan.copy_area / frames, double(plan.shared) / frames, double(plan.joined) / frames,
                double(plan.repeated) / frames, double(plan.unread) / frames, double(plan.draws_skipped) / frames);
  }
  REXLOG_INFO("NativeRenderer: frames prepared on the record thread: {} of {} (kept: watched memory written {}, "
              "something unwatched {}, the last {:08X})",
              prepared_there_, prepared_there_ + prepared_here_, kept_wrote_, kept_unwatched_,
              texture_cache_->last_unwatched() ? texture_cache_->last_unwatched() : buffer_cache_->last_unwatched());
  prepared_there_ = prepared_here_ = kept_wrote_ = kept_unwatched_ = 0;
  if (pipelines_taken_) {
    REXLOG_INFO("NativeRenderer: {} pipelines were ready when first needed, {} in all", pipelines_taken_, pipelines_.size());
    pipelines_taken_ = 0;
  }
  if (pipelines_made_) {
    // (Shader + state combinations met for the first time: a hitch if slow.)
    REXLOG_INFO("NativeRenderer: {} new pipelines made in {:.1f} ms (the slowest {:.1f} ms), {} in all", pipelines_made_,
                pipelines_ms_, pipelines_worst_ms_, pipelines_.size());
    pipelines_made_ = 0;
    pipelines_ms_ = pipelines_worst_ms_ = 0;
  }
  if (checked_frames_) {
    REXLOG_INFO("NativeRenderer: frame plan check: {} frames compared, {} differ (largest difference {}/255), {} by "
                "the driver's rounding alone",
                checked_frames_, checked_wrong_, checked_worst_, checked_rounding_);
  }
  if (layer_stats_.composites) {
    REXLOG_INFO("NativeRenderer: particle layer per frame: {:.1f} sprite draws in {:.1f} layers, {:.1f} runs too "
                "small (full size) (particle_resolution)",
                double(layer_stats_.draws) / n, double(layer_stats_.composites) / n, double(layer_stats_.small_runs) / n);
  }
  layer_stats_ = {};
  const native::RenderTargets::CopyCensus census = render_targets_->TakeCensus();
  REXLOG_INFO("NativeRenderer: copy census per frame: {:.1f} picture copies ({:.1f} never sampled lately), "
              "{:.1f} depth copies (depth part unread {:.1f}, stencil part unread {:.1f})",
              double(census.colour) / n, double(census.colour_unread) / n, double(census.depth) / n,
              double(census.depth_unread) / n, double(census.stencil_unread) / n);
  const native::TextureCache::CheckStats checks = texture_cache_->TakeCheckStats();
  REXLOG_INFO("NativeRenderer: texture checks per frame: {:.1f} unchanged (write watch), {:.1f} "
              "hashed, {:.2f} uploaded ({} into recycled images, {} new); {} missed by the watch",
              checks.unchanged / n, checks.hashed / n, checks.uploaded / n, checks.reused, checks.created,
              checks.missed);
  const native::BufferCache::CheckStats buffers = buffer_cache_->TakeCheckStats();
  REXLOG_INFO("NativeRenderer: mesh buffer checks per frame: {:.1f} unchanged (write watch), {:.1f} hashed; "
              "{} missed by the watch",
              buffers.unchanged / n, buffers.hashed / n, buffers.missed);
  cost_ = Cost{};
}

// WIDESCREEN (widescreen.h): is this draw a flat, untextured 2D quad that
// covers the whole of the game's 16:9 screen (in a picture `frame_wide_`
// times wider, the middle 1 / frame_wide_ of clip x, all of clip y)? The
// game's fades (found 2026-11-07: a 6-vertex untextured simple quad, x 318..962
// of 1280 at 32:9 = the middle 16:9) and dimmers are; the movies' bars
// (black outside, all ours) and the HUD aren't.
bool NativeRenderer::CoversGameScreen(const native::Frame& frame, const native::DrawCommand& d) const {
  if (d.material != native::Material::kSimple || d.textured || d.mesh || !d.layout.stride ||
      d.vertex_count == 0 || d.vertex_count > 6) {
    return false;
  }
  // The vertices of the frame being DRAWN (RecordPasses' pass_frame_ on the
  // record thread). It read frame_ once: since the record thread
  // (findings/57 s.10) that is the NEXT frame the game is filling, so the
  // test looked at other vertices and failed now and then (the title's black
  // background stayed 16:9 for a frame while the main menu came in at 32:9).
  const uint8_t* bytes = reinterpret_cast<const uint8_t*>(frame.vertex_data.data());
  const size_t size = frame.vertex_data.size() * 4;
  float x0 = 1e9f, y0 = 1e9f, x1 = -1e9f, y1 = -1e9f;
  for (uint32_t v = 0; v < d.vertex_count; ++v) {
    const size_t at = size_t(d.vertex_offset) + size_t(v) * d.layout.stride;
    if (at + 12 > size) return false;
    float pos[3];
    std::memcpy(pos, bytes + at, 12);
    float c[4];
    for (int r = 0; r < 4; ++r) {
      c[r] = d.mvp[r] * pos[0] + d.mvp[4 + r] * pos[1] + d.mvp[8 + r] * pos[2] + d.mvp[12 + r];
    }
    if (c[3] <= 0.0f) return false;
    x0 = std::min(x0, c[0] / c[3]), x1 = std::max(x1, c[0] / c[3]);
    y0 = std::min(y0, c[1] / c[3]), y1 = std::max(y1, c[1] / c[3]);
  }
  const float half = 0.98f / frame_wide_;  // the game's screen, a hair in
  return x0 <= -half && x1 >= half && y0 <= -0.98f && y1 >= 0.98f;
}

void NativeRenderer::PrepareScene(VkCommandBuffer cmd, uint64_t submission,
                                  VkDescriptorPool descriptor_pool) {

  const VulkanDevice::Functions& dfn = device_->functions();
  const VkDevice device = device_->device();

  // 1. Immediate-mode geometry: the whole frame's vertices and indices, each
  //    into one upload buffer (draws bind them at their own offsets). And
  //    the block materials' MaterialBlocks, plus one zeroed block at the
  //    end: every draw's descriptor set must fill binding 9, the other draws
  //    point it there.
  VkBuffer vertex_buffer = VK_NULL_HANDLE, index_buffer = VK_NULL_HANDLE;
  VkDeviceSize vertex_base = 0, index_base = 0;
  scene_.copies.clear();
  auto upload = [&](const void* data, size_t bytes, VkBuffer& buffer, VkDeviceSize& offset) {
    if (!bytes) {
      return;
    }
    if (uint8_t* mapping = vertex_pool_->Request(submission, bytes, 16, buffer, offset)) {
      scene_.copies.push_back({mapping, data, bytes});  // copied at submit (SceneState)
    } else {
      REXLOG_WARN("NativeRenderer: frame {} has too much immediate geometry ({} bytes)",
                  pass_frame_.number, bytes);
      buffer = VK_NULL_HANDLE;
    }
  };
  upload(pass_frame_.vertex_data.data(), pass_frame_.vertex_data.size() * 4, vertex_buffer, vertex_base);
  upload(pass_frame_.indices.data(), pass_frame_.indices.size() * 2, index_buffer, index_base);
  VkBuffer block_buffer = VK_NULL_HANDLE;
  VkDeviceSize block_base = 0;
  native::MaterialBlock* blocks = nullptr;
  const size_t block_count = pass_frame_.blocks.size();
  if (uint8_t* mapping =
          uniform_pool_->Request(submission, (block_count + 1) * sizeof(native::MaterialBlock),
                                 kUniformAlignment, block_buffer, block_base)) {
    // The blocks are COPIED AT SUBMIT too, like the geometry above (1 KB per
    // draw, a few hundred KB a frame: ~1.5% of the game thread uncapped,
    // findings/57 s.16). So the zeroed spare block joins the frame's own
    // array, and the per-draw touches further down (texture sizes, flags)
    // write into that array, which is what gets copied: `blocks` points at
    // pass_frame_.blocks, not at the mapping. The array's storage moves into
    // pass_frame_ at the hand-over and lives until the copy.
    pass_frame_.blocks.emplace_back();
    std::memset(&pass_frame_.blocks.back(), 0, sizeof(native::MaterialBlock));
    blocks = pass_frame_.blocks.data();
    scene_.copies.push_back(
        {mapping, blocks, (block_count + 1) * sizeof(native::MaterialBlock)});
  } else {
    // No draw can be set up without it (every set fills binding 9): the
    // frame keeps only its clears and resolves.
    REXLOG_WARN("NativeRenderer: frame {} has too many material-block draws ({})", pass_frame_.number,
                block_count);
  }

  // 2. Images for the game's surfaces and resolve destinations (new ones
  //    are cleared), before anything samples them.
  render_targets_->Prepare(pass_frame_, cmd, submission);
  if (check_targets_) check_targets_->Prepare(pass_frame_, cmd, submission);
  // A texture: our image if the game resolves into it, else from guest memory.
  // Debug aid (--debug_native_emulated_resolves): sample the emulated GPU's
  // resolves (read back into guest memory) instead of our own.
  const bool use_emulated_resolves = REXCVAR_GET(debug_native_emulated_resolves);
  // Those resolves are written by the emulated GPU, past the write watch.
  texture_cache_->UseWriteWatch(!use_emulated_resolves && REXCVAR_GET(debug_native_write_watch));
  buffer_cache_->UseWriteWatch(!use_emulated_resolves && REXCVAR_GET(debug_native_write_watch));
  native::CopyRead copy_read;  // which of the frame's copies the last get_texture found
  auto get_texture = [&](const native::GuestTexture& texture) {
    const native::RenderTargets::TextureView resolved =
        use_emulated_resolves ? native::RenderTargets::TextureView{}
                              : render_targets_->FindTexture(texture);
    copy_read = resolved.copy;
    if (resolved.view) {
      return native::TextureCache::View{resolved.view, resolved.width, resolved.height};
    }
    TickTimer timer(cost_.texture_ticks);
    // A palette copied at its draw (frame.h GuestTexture::snapshot).
    const size_t at = texture.snapshot - 1;  // (wraps for 0 = none: fails the check)
    if (texture.snapshot != 0 && at < pass_frame_.snapshots.size()) {
      return texture_cache_->Get(texture, cmd, submission, pass_frame_.snapshots.data() + at,
                                 pass_frame_.snapshots.size() - at);
    }
    return texture_cache_->Get(texture, cmd, submission);
  };

  // 3. Per draw, outside any render pass: mesh buffers and textures (may
  //    record uploads), descriptor set, pipeline. A draw we can't do fully is
  //    skipped: a missing texture drawn as a plain quad could cover the
  //    whole screen.
  prepared_.assign(pass_frame_.draws.size(), PreparedDraw{});
  uint32_t drawn = 0, meshes = 0, block_drawn = 0;
  // A draw dropped here is a NATIVE GAP (scan.h): named by its material and
  // the reason, counted, and the first time a banner + photo. (Until
  // 2026-11-08 these drops were silent: a missing object left no trace.)
  auto skipped = [](const native::DrawCommand& draw, const char* reason) {
    native::scan::NewGap(std::string("skipped draw: ") + MaterialName(draw.material) +
                         (draw.mesh ? " mesh: " : ": ") + reason);
  };
  for (size_t i = 0; i < pass_frame_.draws.size(); ++i) {
    const native::DrawCommand& d = pass_frame_.draws[i];
    PreparedDraw& p = prepared_[i];
    if (!blocks) {
      skipped(d, "no room for material blocks this frame");
      continue;
    }
    if (!d.targets.colour) {
      // No render target 0. D3D could still draw depth / stencil alone
      // (colour writes off), so this is reported, not assumed harmless.
      skipped(d, "no colour render target (depth / stencil only draw?)");
      continue;
    }
    p.has_depth = d.targets.depth != 0;
    p.samples = uint32_t(render_targets_->SurfaceSamples(d.targets.colour));
    if (d.mesh) {
      TickTimer timer(cost_.buffer_ticks);
      p.vertex_buffer = buffer_cache_->Get(d.vertex_buffer, cmd, submission);
      if (d.index_buffer.present()) {
        p.index_buffer = buffer_cache_->Get(d.index_buffer, cmd, submission);
        if (!p.index_buffer) {
          skipped(d, "its index buffer couldn't be uploaded");
          continue;
        }
      }
      if (!p.vertex_buffer) {
        skipped(d, "its vertex buffer couldn't be uploaded");
        continue;
      }
    } else if (!d.vertex_count || !vertex_buffer || (d.index_count && !index_buffer)) {
      skipped(d, !d.vertex_count ? "no vertices" : "no room in the frame's vertex / index upload");
      continue;
    }
    // The textures (bindings: see kTexturesPerDraw) and how each is sampled.
    // A palettized texture's indices are point-sampled (the shader filters
    // the looked-up colours itself); palettes are point-sampled and clamped.
    VkImageView views[kTexturesPerDraw];
    VkSampler samplers[kTexturesPerDraw];
    auto clamps = [](const native::SamplerState& state) { return state.address_u == 2 && state.address_v == 2; };
    for (uint32_t t = 0; t < kTexturesPerDraw; ++t) {
      views[t] = white_view_;
      samplers[t] = GetSampler(native::SamplerState{});
    }
    // Binds `texture` at `binding`; false if it can't be had (skip the draw).
    auto bind = [&](uint32_t binding, const native::GuestTexture& texture,
                    const native::SamplerState& state, float* size = nullptr) {
      const native::TextureCache::View view = get_texture(texture);
      if (!view.view) {
        // Fetch constant word 1: bits 0-5 format, 12-31 address (4 KB units).
        const uint32_t format = texture.fetch[1] & 0x3F;
        // A NATIVE GAP (scan.h), keyed by material, binding and format (the
        // address changes between runs); the first address goes in the log.
        if (reported_textures_.insert(uint32_t(d.material) << 16 | binding << 8 | format)
                .second) {
          REXLOG_INFO("NativeRenderer: a {} draw's texture {} isn't available (format {}, "
                      "address {:08X})",
                      MaterialName(d.material), binding, format, texture.fetch[1] & 0xFFFFF000u);
        }
        native::scan::NewGap(std::string("texture missing: ") + MaterialName(d.material) +
                             " texture " + std::to_string(binding) + ", format " +
                             std::to_string(format));
        return false;
      }
      views[binding] = view.view;
      p.reads[binding] = copy_read;
      p.reads[binding].clamped = clamps(state);
      // A depth copy (the game's k_24_8 / k_24_8_FLOAT formats, 22 / 23) is
      // filtered only if the GPU can (depth_copy_linear_).
      const uint32_t format = texture.fetch[1] & 0x3F;
      const bool depth_copy = format == 22 || format == 23;
      samplers[binding] =
          GetSampler(depth_copy && !depth_copy_linear_ ? state.Unfiltered() : state);
      if (size) {
        size[0] = float(view.width);
        size[1] = float(view.height);
      }
      return true;
    };
    // Palettes are looked up one entry at a time; the movie's colour planes
    // are bilinear. Both clamped, base level only.
    const native::SamplerState point_clamp = native::SamplerState{2, 2, false}.Unfiltered();
    const native::SamplerState linear_clamp{2, 2, true};
    const bool palettized = d.textured && d.palette.present();
    // A palettized texture's indices are point-sampled at full size (the
    // shader filters the looked-up colours itself, palette.glsl).
    const native::SamplerState texture_state =
        palettized ? d.texture_sampler.Unfiltered() : d.texture_sampler;
    native::MaterialBlock* block =
        d.block != native::DrawCommand::kNoBlock ? &blocks[d.block] : nullptr;
    native::LitParams* lit = block ? &block->lit : nullptr;
    float texture_size[2] = {1, 1};
    bool ok = true;
    switch (d.material) {
      case native::Material::kBink:
        // The movie's three planes (texture = Y, chroma = Cr, Cb): Y as the
        // game's sampler 0 says, the colour planes bilinear and clamped.
        ok = bind(0, d.texture, texture_state) && bind(1, d.chroma[0], linear_clamp) &&
             bind(2, d.chroma[1], linear_clamp);
        break;
      case native::Material::kSimple:
      case native::Material::kMotionTrail:
        if (d.textured) {
          ok = bind(0, d.texture, texture_state, texture_size) &&
               (!palettized || bind(1, d.palette, point_clamp));
        }
        break;
      case native::Material::kLitSimple:
        if (d.textured) {
          ok = bind(0, d.texture, texture_state, lit ? lit->texture_sizes : nullptr) &&
               (!palettized || bind(3, d.palette, point_clamp));
        }
        break;
      case native::Material::kCharacter: {
        const bool normal_palettized = d.normal_palette.present();
        const native::SamplerState normal_state =
            normal_palettized ? d.normal_sampler.Unfiltered() : d.normal_sampler;
        ok = bind(0, d.texture, texture_state, lit ? lit->texture_sizes : nullptr) &&
             (!palettized || bind(3, d.palette, point_clamp)) &&
             (!d.normal_map.present() ||
              bind(1, d.normal_map, normal_state, lit ? lit->texture_sizes + 2 : nullptr)) &&
             (!normal_palettized || bind(4, d.normal_palette, point_clamp)) &&
             (!d.blend_map.present() || bind(2, d.blend_map, d.blend_sampler));
        break;
      }
      case native::Material::kReflect:
        ok = (!d.textured ||
              (bind(0, d.texture, texture_state, lit ? lit->texture_sizes : nullptr) &&
               (!palettized || bind(3, d.palette, point_clamp)))) &&
             bind(1, d.reflection, d.reflection_sampler);
        break;
      case native::Material::kParticle: {
        native::ParticleParams* particle = block ? &block->particle : nullptr;
        ok = !d.textured ||
             (bind(0, d.texture, texture_state,
                   particle ? particle->fog_range_texture_size + 2 : nullptr) &&
              (!palettized || bind(8, d.palette, point_clamp)));
        // The scene's depth (a depth resolve's copy). Without it the sprite
        // is still drawn, just with hard edges.
        if (ok && particle && d.depth_copy.present() &&
            !bind(1, d.depth_copy, d.depth_sampler)) {
          particle->flags[0] &= ~native::kParticleSoft;
        }
        break;
      }
      case native::Material::kWater: {
        // Each sampler as the game bound it. The scene copy and its depth
        // are required; any other texture we can't have stays white (the
        // reflection is switched off without its picture or mask).
        for (uint32_t s = 0; s < native::guest::shader::kWaterSamplers && ok; ++s) {
          const native::GuestTexture& texture = d.device_textures[s];
          if (!texture.present() || bind(s, texture, d.device_samplers[s])) {
            continue;
          }
          if (s == native::guest::shader::kWaterBackgroundSampler ||
              s == native::guest::shader::kWaterDepthSampler) {
            ok = false;
          } else if (block && (s == native::guest::shader::kWaterReflectMapSampler ||
                               s == native::guest::shader::kWaterReflectMaskSampler)) {
            block->water.flags[0] &= ~native::kWaterReflection;
          }
        }
        break;
      }
      case native::Material::kDof:
        // The picture so far and the scene's depth: both required (without
        // them the pass is skipped and the picture stays sharp).
        ok = bind(0, d.texture, texture_state) && bind(1, d.depth_copy, d.depth_sampler);
        break;
      case native::Material::kFxGrid:
        // The picture so far: required (without it the glow is skipped).
        ok = bind(0, d.texture, texture_state);
        break;
      case native::Material::kBumpMega: {
        // Each sampler as the game bound it (guest.h). A palettized texture's
        // indices are point-sampled (the shader filters the looked-up colours
        // itself, the game's way), its palette looked up entry by entry. The
        // diffuse texture is required; any other we can't have switches its
        // effect off (as ReadBumpMegaParams does when one isn't bound).
        namespace sh = native::guest::shader;
        uint32_t* flags = block ? &block->bump_mega.flags[0] : nullptr;
        auto has = [&](uint32_t flag) { return flags && (*flags & flag); };
        for (uint32_t s = 0; s < d.device_textures.size() && ok; ++s) {
          const native::GuestTexture& texture = d.device_textures[s];
          if (!texture.present()) {
            continue;
          }
          native::SamplerState state = d.device_samplers[s];
          if ((s == sh::kBumpMegaDiffuseSampler && has(native::kBumpMegaPalette)) ||
              (s == sh::kBumpMegaNormalSampler && has(native::kBumpMegaPalette2))) {
            state = state.Unfiltered();
          } else if (s == sh::kBumpMegaPaletteSampler || s == sh::kBumpMegaPalette2Sampler) {
            state = point_clamp;
          }
          if (bind(s, texture, state)) {
            continue;
          }
          if (s == sh::kBumpMegaDiffuseSampler) {
            ok = false;
          } else if (flags) {
            *flags &= ~(s == sh::kBumpMegaNormalSampler      ? 0u
                        : s == sh::kBumpMegaBackgroundSampler ? native::kBumpMegaRefract
                        : s == sh::kBumpMegaPaletteSampler    ? native::kBumpMegaPalette
                        : s == sh::kBumpMegaPalette2Sampler   ? native::kBumpMegaPalette2
                                                              : native::kBumpMegaReflect);
            if (s == sh::kBumpMegaNormalSampler) {
              *flags |= native::kBumpMegaNoNormalMap;
            }
          }
        }
        break;
      }
      case native::Material::kShadow: {
        // The stencil copy a depth resolve made earlier in this frame (or a
        // previous one: the image keeps its contents).
        const native::RenderTargets::TextureView copy =
            render_targets_->FindStencilCopy(d.stencil_copy);
        ok = copy.view != VK_NULL_HANDLE;
        if (!ok) {
          skipped(d, "its stencil copy (a depth resolve) wasn't found");
        }
        if (ok) {
          views[0] = copy.view;
          p.reads[0] = copy.copy;
          p.reads[0].clamped = clamps(d.stencil_sampler);
          samplers[0] = GetSampler(d.stencil_sampler);
        }
        break;
      }
    }
    if (!ok) {
      // The texture itself was reported by bind() (or the stencil copy above).
      skipped(d, "a texture it needs isn't available");
      continue;
    }
    if (UsesBlock(d.material) && !block) {
      skipped(d, "no room for its material block");
      continue;
    }
    p.texture_width = texture_size[0];
    p.texture_height = texture_size[1];
    // The descriptor set's contents (allocated + written by RecordPasses).
    static_assert(kTexturesPerDraw == kDrawTextures);
    for (uint32_t t = 0; t < kTexturesPerDraw; ++t) {
      p.images[t] = {samplers[t], views[t], VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL};
    }
    // The draw's MaterialBlock, or the zeroed one after the last.
    p.block_info = {block_buffer,
                    block_base + (block ? d.block : block_count) * sizeof(native::MaterialBlock),
                    sizeof(native::MaterialBlock)};
    // Check the final flags after binding depth. Keep one extra pipeline
    // variant for large overlapping glows (findings/14 s.6). Any difference,
    // including reduced flashes or a debug experiment, uses the full shader.
    const bool soft_glow = d.material == native::Material::kParticle && block &&
                           block->particle.flags[0] == kSoftGlowFlags;
    p.pipeline = GetPipeline(d, p.has_depth, render_targets_->SurfaceSamples(d.targets.colour),
                             soft_glow);
    if (check_targets_) {
      p.plain_pipeline = GetPipeline(d, p.has_depth, render_targets_->SurfaceSamples(d.targets.colour), soft_glow,
                                     false, /*plain=*/true);
    }
    if (!p.pipeline) {
      skipped(d, "its pipeline couldn't be made (shader / state combination)");
    }
    drawn += p.pipeline ? 1 : 0;
    meshes += p.pipeline && d.mesh ? 1 : 0;
    block_drawn += p.pipeline && block ? 1 : 0;
  }
  // The mesh uploads recorded above, visible to the vertex stage.
  buffer_cache_->FinishUploads(cmd);
  scene_.vertex_buffer = vertex_buffer;
  scene_.index_buffer = index_buffer;
  scene_.vertex_base = vertex_base;
  scene_.index_base = index_base;
  scene_.descriptor_pool = descriptor_pool;

  // A line every ~10 s (at 30 fps) so logs show what the native path covers.
  if (++frames_drawn_ % 300 == 1) {
    REXLOG_INFO(
        "NativeRenderer: game frame {}: {} of {} draws ({} meshes, {} with a material block), {} clears, {} vertex bytes; "
        "{} mesh buffers cached, {} KiB uploaded so far",
        pass_frame_.number, drawn, pass_frame_.draws.size(), meshes, block_drawn, pass_frame_.clears.size(),
        pass_frame_.vertex_data.size() * 4, buffer_cache_->buffer_count(),
        buffer_cache_->bytes_uploaded() / 1024);
  }
}

// Console `gpu frame` (gpu_frame_listing.h): one line per command of
// pass_frame_: what it is, its state, its targets and, for a copy ("resolve"),
// the commands that read it before the next copy into the same texture; two
// more lines for the frame copy and the present pass.
std::vector<std::string> NativeRenderer::DescribeCommands() const {
  using Do = native::CommandPlan::Do;
  const native::Frame& frame = pass_frame_;
  std::vector<std::string> out;
  std::unordered_map<uint64_t, uint32_t> written_by;            // copy's key and kind -> command
  std::unordered_map<uint32_t, std::vector<uint32_t>> readers;  // copy command -> readers
  std::vector<std::string> reads(frame.commands.size());
  auto id = [](uint32_t key, native::CopyRead::Kind kind) { return uint64_t(key) << 8 | kind; };
  for (uint32_t ci = 0; ci < frame.commands.size(); ++ci) {
    const native::Command& c = frame.commands[ci];
    if (plan_[ci].action == Do::kSkip) continue;
    if (c.type == native::Command::Type::kResolve) {
      const uint32_t key = render_targets_->TargetOfCopy(plan_[ci].resolve).key;
      if (plan_[ci].resolve.depth) {
        written_by[id(key, native::CopyRead::kDepth)] = written_by[id(key, native::CopyRead::kStencil)] = ci;
      } else {
        written_by[id(key, native::CopyRead::kColour)] = ci;
      }
    } else if (c.type == native::Command::Type::kDraw && prepared_[c.index].pipeline) {
      for (uint32_t k = 0; k < kDrawTextures; ++k) {
        const native::CopyRead& r = prepared_[c.index].reads[k];
        auto it = r.kind ? written_by.find(id(r.key, r.kind)) : written_by.end();
        if (it == written_by.end()) continue;
        readers[it->second].push_back(ci);
        reads[ci] += fmt::format(" s{}=copy {}", k, it->second);
      }
    }
  }
  auto part = [](const native::Region& r) {
    return r.all() ? std::string() : r.empty() ? std::string(" [none]")
                                               : fmt::format(" [{:.3f},{:.3f}-{:.3f},{:.3f}]", r.x0, r.y0, r.x1, r.y1);
  };
  for (uint32_t ci = 0; ci < frame.commands.size(); ++ci) {
    const native::Command& c = frame.commands[ci];
    const native::CommandPlan& plan = plan_[ci];
    std::string how = plan.action == Do::kSkip             ? fmt::format("SKIP ({}) ", plan.why)
                      : plan.action == Do::kShareToTexture ? "SHARE "
                      : plan.action == Do::kShareToSurface ? "SHARE "
                                                           : "";
    if (plan.whole) how += "WHOLE ";
    if (plan.overwrites && plan.action == Do::kRun) how += "OVERWRITES ";
    if (plan.behind) how += "BEHIND ";
    switch (c.type) {
      case native::Command::Type::kDraw: {
        const native::DrawCommand& d = frame.draws[c.index];
        const PreparedDraw& p = prepared_[c.index];
        const native::Stencil& st = d.stencil;
        out.push_back(fmt::format(
            "{}draw {}{} {} n{}{} | col {:08X} depth {:08X} mask {:X} {}x | {}{}{}{} zfunc {} | blend {} {}/{} {}{}{}{}{}{}{}",
            how, GpuSectionOf(d), p.pipeline ? "" : " (NOT DRAWN)", d.mesh ? "mesh" : "imm",
            d.index_count ? d.index_count : d.vertex_count, part(plan.region), d.targets.colour, d.targets.depth,
            d.colour_mask & 0xF, p.samples, d.depth_test ? "Z" : "-", d.depth_write ? "W" : "-", st.enable ? "S" : "-",
            d.cull ? "C" : "-", d.depth_func, d.blend.enable ? 1 : 0, d.blend.src, d.blend.dst, d.alpha_test ? "atest " : "",
            d.textured ? "tex " : "", d.palette.present() ? "pal " : "", d.fog ? "fog " : "",
            d.block != native::DrawCommand::kNoBlock ? "block " : "", reads[ci],
            st.enable ? fmt::format(" stencil func {} ref {} ops {}{}{} / {}{}{} write {:02X}", st.func, st.reference,
                                    st.fail, st.depth_fail, st.pass, st.back_fail, st.back_depth_fail, st.back_pass,
                                    st.write_mask)
                      : ""));
        break;
      }
      case native::Command::Type::kClear: {
        const native::ClearCommand& k = frame.clears[c.index];
        std::string rects;
        for (const auto& r : k.rects) rects += fmt::format(" ({},{})-({},{})", r[0], r[1], r[2], r[3]);
        out.push_back(fmt::format("{}clear{}{}{} | col {:08X} depth {:08X} |{}", how, k.colour ? " colour" : "",
                                  k.depth ? " depth" : "", k.stencil ? " stencil" : "", k.targets.colour,
                                  k.targets.depth, rects));
        break;
      }
      case native::Command::Type::kResolve: {
        const native::ResolveCommand& r =
            plan.action == Do::kSkip && !plan.resolve.source ? frame.resolves[c.index] : plan.resolve;
        std::string who;
        for (uint32_t reader : readers[ci]) who += fmt::format(" {}", reader);
        out.push_back(fmt::format("{}copy {} {:08X} {}x -> {:08X} rect ({},{})-({},{}) to ({},{}){}{}{} | read by:{}", how,
                                  r.depth ? "DEPTH" : "colour", r.source, int(render_targets_->SurfaceSamples(r.source)),
                                  r.dest.fetch[1] & 0xFFFFF000u, r.x0, r.y0, r.x1, r.y1, r.dest_x, r.dest_y, part(plan.region),
                                  r.depth ? " stencil" + part(plan.stencil_region) : "", r.frontbuffer ? " FRONTBUFFER" : "", who));
        break;
      }
      default:
        out.push_back("split-screen view");
    }
  }
  out.push_back("frame copy (frontbuffer texture -> our picture)");
  out.push_back("present (our picture -> the window's)");
  return out;
}

// "kind <tab> texture <tab> x y z" per command, for the performance report
// (debug/performance_report.cpp adds up the commands with the same one): the
// kind of work as gpu_profiler.h names it, the picture on it (its size and
// address: tells two waterfalls apart), and where in the world it stands.
std::vector<std::string> NativeRenderer::LabelCommands() const {
  std::vector<std::string> out;
  out.reserve(pass_frame_.commands.size() + 2);
  for (const native::Command& c : pass_frame_.commands) {
    if (c.type == native::Command::Type::kDraw) {
      const native::DrawCommand& d = pass_frame_.draws[c.index];
      // (Fetch constant words 1 and 2: address; width - 1 and height - 1.)
      const uint32_t address = d.texture.fetch[1] & 0xFFFFF000u, size = d.texture.fetch[2];
      std::string label = GpuSectionOf(d);
      label += '\t';
      if (address) label += fmt::format("{}x{} picture {:08X}", (size & 0x1FFF) + 1, (size >> 13 & 0x1FFF) + 1, address);
      label += '\t';
      if (d.has_place) label += fmt::format("{:.1f} {:.1f} {:.1f}", d.place[0], d.place[1], d.place[2]);
      out.push_back(std::move(label));
    } else {
      out.push_back(c.type == native::Command::Type::kClear     ? "clears\t\t"
                    : c.type == native::Command::Type::kResolve ? "copies of the picture and its depth\t\t"
                                                                : "split-screen views\t\t");
    }
  }
  out.push_back("copies of the picture and its depth\t\t");
  out.push_back("showing the finished picture\t\t");
  return out;
}

// The second half (RECORD THREAD, native_renderer.h): only pass_frame_,
// prepared_, scene_, the render targets and our images; no guest memory.
void NativeRenderer::RecordPasses(VkCommandBuffer cmd) {
  const VulkanDevice::Functions& dfn = device_->functions();
  const VkDevice device = device_->device();
  const native::Frame& frame = pass_frame_;
  // Console `gpu resolves`: this frame's resolve list, kept every 60th frame
  // (which copies a frame makes, how big, from what: the copies are a big part
  // of the GPU's time on small GPUs, gpu_profiler.h).
  if (frames_drawn_ % 60 == 0) {
    std::string list = fmt::format("{} resolves in a frame:\n", frame.resolves.size());
    for (const native::ResolveCommand& r : frame.resolves) {
      list += fmt::format("  {} surface {:08X} {}x samples, rect {}x{} at ({},{}) -> texture {:08X}{}\n",
                          r.depth ? "DEPTH " : "colour", r.source,
                          int(render_targets_->SurfaceSamples(r.source)), r.x1 - r.x0, r.y1 - r.y0, r.x0,
                          r.y0, r.dest.fetch[1] & 0xFFFFF000u, r.frontbuffer ? " (frontbuffer)" : "");
    }
    native::SetResolveListForConsole(std::move(list));
  }
  const VkBuffer vertex_buffer = scene_.vertex_buffer, index_buffer = scene_.index_buffer;
  const VkDeviceSize vertex_base = scene_.vertex_base, index_base = scene_.index_base;
  // GPU time per kind of work (gpu_profiler.h); not of the check's second picture.
  auto mark = [&](const char* section) {
    if (!recording_check_) gpu_profiler_.Mark(cmd, section);
  };
  // A gap (scan.h) is reported on the game thread (FinishRecordedFrame).
  auto skipped = [this](const native::DrawCommand& draw, const char* reason) {
    pass_gaps_.push_back(std::string("skipped draw: ") + MaterialName(draw.material) +
                         (draw.mesh ? " mesh: " : ": ") + reason);
  };

  // 4. The game's commands in order: draws and clears go into a render pass
  //    on their surfaces (RenderTargets opens a new one when the surfaces
  //    change), resolves become image copies between passes.
  //    State tracking below only avoids re-binding what's already bound; a
  //    new render pass resets it (the scissor is per pass).
  bool in_pass = false;
  native::Targets pass_targets;
  VkViewport bound_viewport{};
  bool viewport_set = false;
  VkPipeline bound = VK_NULL_HANDLE;
  VkBuffer bound_vertices = VK_NULL_HANDLE, bound_indices = VK_NULL_HANDLE;
  VkDeviceSize bound_vertex_offset = 0;
  // Opens (or keeps) the pass for `targets`; false = skip the command.
  // (`overwrites`: its first draw replaces every pixel.)
  VkRect2D bound_scissor{};
  auto enter_pass = [&](const native::Targets& targets, bool overwrites = false) {
    if (in_pass && targets == pass_targets) {
      return true;
    }
    bool has_depth = false;
    if (!render_targets_->BeginPass(targets, cmd, has_depth, overwrites)) {
      in_pass = false;
      return false;
    }
    in_pass = true;
    pass_targets = targets;
    const VkExtent2D extent = render_targets_->pass_extent();
    const VkRect2D scissor{{0, 0}, extent};
    dfn.vkCmdSetScissor(cmd, 0, 1, &scissor);
    bound_scissor = scissor;
    viewport_set = false;
    return true;
  };
  // The game's viewport (usually the whole surface). Vulkan wants a positive
  // size and depths within 0..1 (min > max is fine: the game's flipped
  // depth range).
  // In the game's pixels, at the render scale (render_targets.h).
  // (Widescreen: x and widths by the sideways scale, render_targets.h.)
  const float scale = render_targets_->scale(), scale_x = render_targets_->scale_x();
  auto to_vulkan = [&](const native::Viewport& v) {
    VkViewport out{v.x * scale_x, v.y * scale, v.width * scale_x, v.height * scale,
                   std::clamp(v.min_z, 0.0f, 1.0f), std::clamp(v.max_z, 0.0f, 1.0f)};
    if (out.width <= 0.0f || out.height <= 0.0f) {
      const VkExtent2D extent = render_targets_->pass_extent();
      out.x = out.y = 0.0f;
      out.width = float(extent.width);
      out.height = float(extent.height);
    }
    return out;
  };
  // THE FRAME PLAN (frame_plan.h, findings/73): made before any command is
  // recorded: which commands anything on the screen depends on, and where.
  using Do = native::CommandPlan::Do;
  native::PlanLevel level = native::PlanLevel(std::clamp(REXCVAR_GET(native_frame_plan), 0, 2));
  // (The emulated GPU's copies come through guest memory: nothing to plan by.)
  if (recording_check_ || REXCVAR_GET(debug_native_emulated_resolves)) level = native::PlanLevel::kNone;
  native::FramePlan check_plan;
  native::FramePlan& plan = recording_check_ ? check_plan : plan_;
  plan_draws_.resize(frame.draws.size());
  for (size_t i = 0; i < frame.draws.size(); ++i) {
    plan_draws_[i].drawn = prepared_[i].pipeline != VK_NULL_HANDLE;
    plan_draws_[i].reads = prepared_[i].reads;
  }
  plan.Build(frame, plan_draws_, *render_targets_, level);
  if (!recording_check_) {
    for (uint32_t key : plan.TakeSurprises()) {
      REXLOG_WARN("NativeRenderer: the picture copied to {:08X} was read a frame later, and had been cut "
                  "(one frame may have looked wrong; kept whole from now on)", key);
    }
  }
  // (The check: what the plan leaves out is filled with garbage.)
  const bool poison = check_targets_ && !recording_check_ && level != native::PlanLevel::kNone;
  render_targets_->PoisonCopies(poison);
  // PARTICLE LAYER (particle_resolution 1 = half, 2 = quarter; findings/14
  // s.8). Overlapping see-through glows are what small GPUs choke on (issue
  // #42): each covers much of the screen, so the GPU blends the same pixels
  // over and over. A RUN of back-to-back sprite draws that qualify
  // (LayerEligible) goes into a layer 1/2 or 1/4 the size, then one pass
  // puts it on the scene (particle_layer.frag: scene x T + C, exact for any
  // mix of additive and "over" sprites). Only the resolution changes: same
  // sprites, same shader, same order.
  // A sprite qualifies when the layer can stand in for the scene exactly:
  //   * blending additive (ONE, ONE) or "over" (SRC_ALPHA, 1 - SRC_ALPHA);
  //   * it tests the scene's depth without writing it, no stencil. The
  //     layer tests against the depth surface AS IT IS when the run starts,
  //     shrunk to the layer's size (RenderTargets::LayerDepth): what the
  //     full-size draws would test against, since none of them writes depth.
  const int layer_div = std::clamp(REXCVAR_GET(particle_resolution), 0, 2) == 2   ? 4
                        : std::clamp(REXCVAR_GET(particle_resolution), 0, 2) == 1 ? 2
                                                                                  : 1;
  std::vector<uint32_t> layer_end(layer_div > 1 ? frame.commands.size() : 0, 0);  // run start -> one past its end
  std::vector<std::array<float, 4>> layer_bounds(layer_end.size());  // run start -> its screen part (0..1)
  if (layer_div > 1) {
    auto eligible = [&](const native::DrawCommand& d, const PreparedDraw& pd) {
      if (d.material != native::Material::kParticle || !pd.pipeline || !d.blend.enable || d.blend.op != 0) return false;
      const bool add = d.blend.src == 1 && d.blend.dst == 1, over = d.blend.src == 6 && d.blend.dst == 7;
      return (add || over) && d.depth_test && !d.depth_write && !d.stencil.enable && d.targets.depth &&
             (d.depth_func == 6 || d.depth_func == 4);  // "in front of the scene" (reversed z)
    };
    // Where a sprite draw lands, 0..1 across its viewport from the top left
    // (its vertices through its MVP, like the draw list's "rect"). A vertex
    // behind the camera = its triangles may cover anything: the whole view.
    const uint8_t* vertex_bytes = reinterpret_cast<const uint8_t*>(frame.vertex_data.data());
    const size_t vertex_size = frame.vertex_data.size() * 4;
    auto bounds_of = [&](const native::DrawCommand& d, float b[4]) {
      if (d.mesh || !d.layout.stride || !d.vertex_count) {
        b[0] = b[1] = 0.0f, b[2] = b[3] = 1.0f;
        return;
      }
      for (uint32_t v = 0; v < d.vertex_count; ++v) {
        const size_t at = size_t(d.vertex_offset) + size_t(v) * d.layout.stride;
        if (at + 12 > vertex_size) break;
        float pos[3];
        std::memcpy(pos, vertex_bytes + at, 12);
        float c[4];
        for (int r = 0; r < 4; ++r) c[r] = d.mvp[r] * pos[0] + d.mvp[4 + r] * pos[1] + d.mvp[8 + r] * pos[2] + d.mvp[12 + r];
        if (c[3] <= 1e-6f) {
          b[0] = b[1] = 0.0f, b[2] = b[3] = 1.0f;
          return;
        }
        const float u = 0.5f + 0.5f * c[0] / c[3], w = 0.5f - 0.5f * c[1] / c[3];
        b[0] = std::min(b[0], u), b[1] = std::min(b[1], w), b[2] = std::max(b[2], u), b[3] = std::max(b[3], w);
      }
    };
    size_t run_start = SIZE_MAX;
    native::Targets run_targets;
    float run_bounds[4];
    auto close_run = [&](size_t end) {
      if (run_start != SIZE_MAX) {
        const float x0 = std::clamp(run_bounds[0], 0.0f, 1.0f), y0 = std::clamp(run_bounds[1], 0.0f, 1.0f);
        const float x1 = std::clamp(run_bounds[2], 0.0f, 1.0f), y1 = std::clamp(run_bounds[3], 0.0f, 1.0f);
        // Too small to gain anything (the run's own passes would cost more
        // than its pixels): drawn at full size as before.
        if ((x1 - x0) * (y1 - y0) >= 0.02f) {
          layer_end[run_start] = uint32_t(end);
          layer_bounds[run_start] = {x0, y0, x1, y1};
        } else {
          ++layer_stats_.small_runs;
        }
      }
      run_start = SIZE_MAX;
    };
    for (size_t ci = 0; ci < frame.commands.size(); ++ci) {
      const native::Command& c = frame.commands[ci];
      // Not drawn: it neither starts nor ends a run, so fewer, larger layers
      // than the game's list would give. (While the frame plan is being
      // checked, both pictures get the game's grouping: two small runs that
      // become one large enough for the layer look a little different, up to
      // 75/255 on a few hundred pixels, and that would hide real mistakes.)
      if (plan[ci].action == Do::kSkip && !REXCVAR_GET(debug_frame_plan_check)) continue;
      if (c.type == native::Command::Type::kDraw) {
        const native::DrawCommand& d = frame.draws[c.index];
        if (eligible(d, prepared_[c.index])) {
          if (run_start != SIZE_MAX && d.targets != run_targets) close_run(ci);
          if (run_start == SIZE_MAX) {
            run_start = ci;
            run_targets = d.targets;
            run_bounds[0] = run_bounds[1] = 1e9f, run_bounds[2] = run_bounds[3] = -1e9f;
          }
          bounds_of(d, run_bounds);
          continue;
        }
        close_run(ci);
        continue;
      }
      close_run(ci);
    }
    close_run(frame.commands.size());
  }
  bool layer_active = false;
  size_t layer_until = 0;
  VkDescriptorImageInfo layer_depth{};  // binding 2 of the layer's sprites (particle.frag)
  VkRect2D layer_surface_rect{};        // the run's part of the scene surface (the composite)
  native::Targets layer_targets;
  // The layer's run is over: put it on the scene.
  auto finish_layer = [&]() {
    layer_active = false;
    in_pass = false;
    bound = VK_NULL_HANDLE;
    viewport_set = false;
    const VkImageView view = render_targets_->FinishLayer(cmd);
    mark("particle layer: put on the picture");
    if (!view || !enter_pass(layer_targets)) return;
    const VkPipeline pipeline = GetLayerCompositePipeline(render_targets_->SurfaceSamples(layer_targets.colour));
    if (!pipeline) return;
    VkDescriptorSet set = VK_NULL_HANDLE;
    VkDescriptorSetAllocateInfo info{VK_STRUCTURE_TYPE_DESCRIPTOR_SET_ALLOCATE_INFO};
    info.descriptorPool = scene_.descriptor_pool;
    info.descriptorSetCount = 1;
    info.pSetLayouts = &draw_set_layout_;
    if (dfn.vkAllocateDescriptorSets(device, &info, &set) != VK_SUCCESS) return;
    const VkDescriptorImageInfo image{GetSampler(native::SamplerState{}), view,
                                      VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL};
    VkWriteDescriptorSet write{VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET};
    write.dstSet = set;
    write.dstBinding = 0;
    write.descriptorCount = 1;
    write.descriptorType = VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER;
    write.pImageInfo = &image;
    dfn.vkUpdateDescriptorSets(device, 1, &write, 0, nullptr);
    const VkExtent2D extent = render_targets_->pass_extent();
    dfn.vkCmdBindPipeline(cmd, VK_PIPELINE_BIND_POINT_GRAPHICS, pipeline);
    const VkViewport whole{0.0f, 0.0f, float(extent.width), float(extent.height), 0.0f, 1.0f};
    dfn.vkCmdSetViewport(cmd, 0, 1, &whole);
    dfn.vkCmdSetScissor(cmd, 0, 1, &layer_surface_rect);  // only the run's part
    bound_scissor = layer_surface_rect;
    dfn.vkCmdBindDescriptorSets(cmd, VK_PIPELINE_BIND_POINT_GRAPHICS, draw_layout_, 0, 1, &set, 0, nullptr);
    const float push[4] = {1.0f / float(extent.width), 1.0f / float(extent.height), 0.0f, 0.0f};
    dfn.vkCmdPushConstants(cmd, draw_layout_, VK_SHADER_STAGE_VERTEX_BIT | VK_SHADER_STAGE_FRAGMENT_BIT, 0,
                           sizeof(push), push);
    dfn.vkCmdDraw(cmd, 3, 1, 0, 0);
    ++layer_stats_.composites;
  };
  // Console `gpu frame` (gpu_frame_listing.h): time every command of this
  // frame on its own. Two frames are "the same" when their commands are.
  uint64_t listing_signature = 1469598103934665603ull;
  for (const native::Command& c : frame.commands) {
    uint64_t v = uint64_t(c.type);
    if (c.type == native::Command::Type::kDraw) {
      const native::DrawCommand& d = frame.draws[c.index];
      v = v * 31 + uint64_t(d.material) + (d.mesh ? 100 : 0);
    }
    listing_signature = (listing_signature ^ v) * 1099511628211ull;
  }
  const bool listing =
      !recording_check_ && gpu_listing_.Begin(cmd, slot_index_, listing_signature, frame.commands.size() + 2);
  if (listing && gpu_listing_.wants_text()) {
    gpu_listing_.SetText(gpu_listing_.wants_labels() ? LabelCommands() : DescribeCommands());
  }
  // In the plan's order (the game's, with the sky behind the solid world).
  uint32_t before = UINT32_MAX;  // the command recorded last
  for (const uint32_t ci : plan.order()) {
    const native::Command& command = frame.commands[ci];
    if (listing && before != UINT32_MAX) gpu_listing_.After(cmd, before);
    before = ci;
    if (layer_active && ci >= layer_until) finish_layer();
    if (layer_div > 1 && layer_end[ci] != 0) {
      // A run starts: open the layer at 1/2 or 1/4 of its surface's size.
      layer_targets = frame.draws[command.index].targets;
      const VkExtent2D ext = render_targets_->SurfaceExtent(layer_targets.colour);
      const uint32_t lw = std::max(1u, (ext.width + layer_div - 1) / layer_div);
      const uint32_t lh = std::max(1u, (ext.height + layer_div - 1) / layer_div);
      // The run's screen part: in surface pixels (2 pixels' margin) for the
      // composite, in layer pixels (1 more) for the clear, depth and sprites.
      const std::array<float, 4>& b = layer_bounds[ci];
      auto px = [](float f, uint32_t n, int pad) {
        return std::clamp(int32_t(std::floor(f * float(n))) + pad, 0, int32_t(n));
      };
      const int32_t sx0 = px(b[0], ext.width, -2), sy0 = px(b[1], ext.height, -2);
      const int32_t sx1 = px(b[2], ext.width, 3), sy1 = px(b[3], ext.height, 3);
      layer_surface_rect = {{sx0, sy0}, {uint32_t(std::max(sx1 - sx0, 1)), uint32_t(std::max(sy1 - sy0, 1))}};
      const int32_t lx0 = std::max(sx0 / layer_div - 1, 0), ly0 = std::max(sy0 / layer_div - 1, 0);
      const int32_t lx1 = std::min((sx1 + layer_div - 1) / layer_div + 1, int32_t(lw));
      const int32_t ly1 = std::min((sy1 + layer_div - 1) / layer_div + 1, int32_t(lh));
      const VkRect2D layer_rect{{lx0, ly0}, {uint32_t(std::max(lx1 - lx0, 1)), uint32_t(std::max(ly1 - ly0, 1))}};
      const VkImageView depth_view =
          ext.width ? render_targets_->LayerDepth(layer_targets.depth, lw, lh, layer_div, layer_rect, cmd) : VK_NULL_HANDLE;
      in_pass = false;
      bound = VK_NULL_HANDLE;
      layer_depth = {GetSampler(native::SamplerState{}.Unfiltered()), depth_view,
                     VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL};
      if (depth_view && render_targets_->BeginLayerPass(lw, lh, layer_rect, cmd)) {
        layer_active = true;
        layer_until = layer_end[ci];
        in_pass = false;
        bound = VK_NULL_HANDLE;
        viewport_set = false;
        dfn.vkCmdSetScissor(cmd, 0, 1, &layer_rect);
        layer_stats_.draws += layer_until - ci;
      }
    }
    const native::CommandPlan& todo = plan[ci];
    if (todo.action == Do::kSkip) {  // nothing on the screen depends on it
      if (poison && command.type == native::Command::Type::kResolve && todo.poison) {
        render_targets_->PoisonCopy(todo.resolve, cmd);
        in_pass = false;
      }
      continue;
    }
    if (command.type == native::Command::Type::kResolve) {
      const native::ResolveCommand& r = todo.resolve;
      using Mirror = native::ResolveCommand::Mirror;
      if (r.mirror == Mirror::kReuse && render_targets_->ReuseMirror(r, cmd)) {
        in_pass = false;
        bound = VK_NULL_HANDLE;
        continue;
      }
      if (todo.action != Do::kShareToTexture || !render_targets_->ShareToTexture(r, cmd)) {
        // Three kinds, timed apart (gpu_profiler.h): which copies are worth cutting.
        mark(r.depth ? "resolves: depth + stencil copies"
             : render_targets_->SurfaceSamples(r.source) != VK_SAMPLE_COUNT_1_BIT
                 ? "resolves: picture, anti-aliasing averaged"
                 : "resolves: picture copies (1x)");
        render_targets_->Resolve(r, cmd, todo.region, todo.stencil_region);
      }
      if (r.mirror == Mirror::kKeep) render_targets_->KeepMirror(r);
      in_pass = false;
      // A resolve may run a pass of its own (the multisampled depth copy)
      // with its own pipeline bound: the next draw binds its pipeline again
      // even if it's the one used before the resolve.
      bound = VK_NULL_HANDLE;
      continue;
    }
    if (command.type == native::Command::Type::kView) {
      // Split screen (frame.h ViewCommand): save a view / put them together.
      const native::ViewCommand& v = frame.views[command.index];
      mark("split-screen views");
      if (v.compose) {
        split_screen::Layout layout;
        layout.stacked = v.stacked, layout.three = v.three, layout.three_top = v.three_top;
        layout.swapped = v.swapped;
        render_targets_->ComposeViews(v.surface, v.count, layout, cmd);
      } else {
        render_targets_->SaveView(v.surface, v.view, cmd);
      }
      in_pass = false;
      bound = VK_NULL_HANDLE;
      continue;
    }
    if (command.type == native::Command::Type::kClear) {
      const native::ClearCommand& c = frame.clears[command.index];
      mark("clears");
      // The whole surface: the next pass starts with it (render_targets.h
      // "CLEARS WAIT"). Not for the depth or stencil alone in the middle of a
      // pass (the shadows' stencil): there it's cheaper done on the spot.
      if (todo.whole && !(in_pass && c.targets == pass_targets && !c.colour) &&
          render_targets_->SetPendingClear(c, cmd)) {
        in_pass = false;
        continue;
      }
      if (!enter_pass(c.targets)) {
        continue;
      }
      VkClearAttachment attachments[2]{};
      uint32_t count = 0;
      if (c.colour) {
        attachments[count].aspectMask = VK_IMAGE_ASPECT_COLOR_BIT;
        attachments[count].colorAttachment = 0;
        std::memcpy(attachments[count].clearValue.color.float32, c.colour_value,
                    sizeof(c.colour_value));
        ++count;
      }
      if (c.depth || c.stencil) {
        attachments[count].aspectMask = (c.depth ? VK_IMAGE_ASPECT_DEPTH_BIT : 0) |
                                        (c.stencil ? VK_IMAGE_ASPECT_STENCIL_BIT : 0);
        attachments[count].clearValue.depthStencil = {std::clamp(c.depth_value, 0.0f, 1.0f),
                                                      c.stencil_value};
        ++count;
      }
      // The game's rectangles (the tiling strips), or the whole surface.
      const VkExtent2D extent = render_targets_->pass_extent();
      VkClearRect rects[16];
      uint32_t rect_count = 0;
      for (const auto& r : c.rects) {
        const int32_t x0 = std::clamp(native::ScaleSize(r[0], scale_x), 0, int32_t(extent.width));
        const int32_t y0 = std::clamp(native::ScaleSize(r[1], scale), 0, int32_t(extent.height));
        const int32_t x1 = std::clamp(native::ScaleSize(r[2], scale_x), x0, int32_t(extent.width));
        const int32_t y1 = std::clamp(native::ScaleSize(r[3], scale), y0, int32_t(extent.height));
        if (x1 > x0 && y1 > y0 && rect_count < 16) {
          rects[rect_count++] = {{{x0, y0}, {uint32_t(x1 - x0), uint32_t(y1 - y0)}}, 0, 1};
        }
      }
      if (c.rects.empty() || todo.whole) {
        rects[0] = {{{0, 0}, extent}, 0, 1};
        rect_count = 1;
      }
      if (count && rect_count) {
        dfn.vkCmdClearAttachments(cmd, count, attachments, rect_count, rects);
      }
      continue;
    }
    const native::DrawCommand& d = frame.draws[command.index];
    const PreparedDraw& p = prepared_[command.index];
    if (!p.pipeline) {
      continue;  // reported above (or a skipped draw)
    }
    // A quad that only carries a finished picture onto this surface.
    if (todo.action == Do::kShareToSurface) {
      if (render_targets_->ShareToSurface(d.targets.colour, prepared_[command.index].reads[0].key, cmd)) {
        in_pass = false;
        continue;
      }
    }
    // Its descriptor set (the textures + MaterialBlock PrepareScene found).
    PreparedDraw& pd = prepared_[command.index];
    VkDescriptorSetAllocateInfo alloc_info{VK_STRUCTURE_TYPE_DESCRIPTOR_SET_ALLOCATE_INFO};
    alloc_info.descriptorPool = scene_.descriptor_pool;
    alloc_info.descriptorSetCount = 1;
    alloc_info.pSetLayouts = &draw_set_layout_;
    if (dfn.vkAllocateDescriptorSets(device, &alloc_info, &pd.set) != VK_SUCCESS) {
      skipped(d, "more draws than descriptor sets this frame (kMaxDrawsPerFrame)");
      continue;
    }
    if (layer_active) pd.images[2] = layer_depth;  // the layer's own depth test (particle.frag)
    // The frame's own copies: whichever image holds each one right now.
    for (uint32_t k = 0; k < kTexturesPerDraw; ++k) {
      if (pd.reads[k].kind == native::CopyRead::kNone) continue;
      if (const VkImageView view = render_targets_->ViewOf(pd.reads[k])) pd.images[k].imageView = view;
    }
    VkWriteDescriptorSet writes[2]{};
    writes[0].sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET;
    writes[0].dstSet = pd.set;
    writes[0].dstBinding = 0;
    writes[0].descriptorCount = kTexturesPerDraw;
    writes[0].descriptorType = VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER;
    writes[0].pImageInfo = pd.images;
    writes[1].sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET;
    writes[1].dstSet = pd.set;
    writes[1].dstBinding = kBlockBinding;
    writes[1].descriptorCount = 1;
    writes[1].descriptorType = VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER;
    writes[1].pBufferInfo = &pd.block_info;
    dfn.vkUpdateDescriptorSets(device, 2, writes, 0, nullptr);
    if (!layer_active && !enter_pass(d.targets, todo.overwrites)) {
      skipped(d, "its render pass couldn't be opened (surfaces)");
      continue;
    }
    mark(GpuSectionOf(d));
    // Only the part of the picture somebody looks at (frame_plan.h).
    if (!layer_active) {
      const VkExtent2D extent = render_targets_->pass_extent();
      VkRect2D scissor{{0, 0}, extent};
      if (!todo.region.all()) {
        const int32_t x0 = std::max(int32_t(std::floor(todo.region.x0 * float(extent.width))) - 1, 0);
        const int32_t y0 = std::max(int32_t(std::floor(todo.region.y0 * float(extent.height))) - 1, 0);
        const int32_t x1 = std::min(int32_t(std::ceil(todo.region.x1 * float(extent.width))) + 1, int32_t(extent.width));
        const int32_t y1 = std::min(int32_t(std::ceil(todo.region.y1 * float(extent.height))) + 1, int32_t(extent.height));
        scissor = {{x0, y0}, {uint32_t(std::max(x1 - x0, 0)), uint32_t(std::max(y1 - y0, 0))}};
      }
      if (std::memcmp(&scissor, &bound_scissor, sizeof(scissor)) != 0) {
        dfn.vkCmdSetScissor(cmd, 0, 1, &scissor);
        bound_scissor = scissor;
      }
    }
    // In the particle layer: the layer's own pipeline (1x, layer blending,
    // no depth test) and the viewport at the layer's scale.
    const VkPipeline pipeline =
        layer_active ? GetPipeline(d, false, VK_SAMPLE_COUNT_1_BIT, false, /*layer=*/true)
        : recording_check_ && p.plain_pipeline ? p.plain_pipeline
                                               : p.pipeline;
    if (!pipeline) continue;
    if (pipeline != bound) {
      dfn.vkCmdBindPipeline(cmd, VK_PIPELINE_BIND_POINT_GRAPHICS, pipeline);
      bound = pipeline;
    }
    VkViewport viewport = to_vulkan(d.viewport);
    // The sky, drawn after the solid world: at depth 0, so the game's own
    // test only passes where the depth is still 0 (frame_plan.h, BEHIND).
    if (todo.behind) viewport.minDepth = viewport.maxDepth = 0.0f;
    if (layer_active) {
      const float k = 1.0f / float(layer_div);
      viewport.x *= k, viewport.y *= k, viewport.width *= k, viewport.height *= k;
    }
    if (!viewport_set || std::memcmp(&viewport, &bound_viewport, sizeof(viewport)) != 0) {
      dfn.vkCmdSetViewport(cmd, 0, 1, &viewport);
      bound_viewport = viewport;
      viewport_set = true;
    }
    // Stencil reference and masks (dynamic in every scene pipeline; cheap
    // enough to set per draw).
    const VkStencilFaceFlags both = VK_STENCIL_FACE_FRONT_AND_BACK;
    dfn.vkCmdSetStencilReference(cmd, both, d.stencil.reference);
    dfn.vkCmdSetStencilCompareMask(cmd, both, d.stencil.read_mask);
    dfn.vkCmdSetStencilWriteMask(cmd, both, d.stencil.write_mask);
    // Meshes: their own buffers. Immediate draws: the frame's shared buffers,
    // vertices bound at the draw's own start (its layout may differ from the
    // previous draw's), indices at the start (the draw picks its first index).
    const VkBuffer vertices = d.mesh ? p.vertex_buffer : vertex_buffer;
    const VkDeviceSize vertex_offset = d.mesh ? 0 : vertex_base + d.vertex_offset;
    if (vertices != bound_vertices || vertex_offset != bound_vertex_offset) {
      dfn.vkCmdBindVertexBuffers(cmd, 0, 1, &vertices, &vertex_offset);
      bound_vertices = vertices;
      bound_vertex_offset = vertex_offset;
    }
    const VkBuffer indices =
        d.mesh ? p.index_buffer : d.index_count ? index_buffer : VkBuffer(VK_NULL_HANDLE);
    if (indices && indices != bound_indices) {
      dfn.vkCmdBindIndexBuffer(cmd, indices, d.mesh ? 0 : index_base, VK_INDEX_TYPE_UINT16);
      bound_indices = indices;
    }
    dfn.vkCmdBindDescriptorSets(cmd, VK_PIPELINE_BIND_POINT_GRAPHICS, draw_layout_, 0, 1, &p.set,
                                0, nullptr);
    if (UsesBlock(d.material)) {
      // Everything is in the draw's MaterialBlock.
    } else if (d.material == native::Material::kBink) {
      BinkParams bink{};
      std::memcpy(bink.c, d.colour_matrix, sizeof(bink.c));
      bink.screen_size[0] = float(kWidth);
      bink.screen_size[1] = float(kHeight);
      bink.screen_size[2] = frame_wide_;  // widescreen: the movie's height back to full (bink.vert)
      // MOVIE SIDES (flag movie_sides): in a wide picture, the same frame
      // first, over the whole picture, as the backdrop look (bink.vert /
      // bink.frag, screen_size.w = 1 blurred, 2 aurora); the movie on top.
      const int sides = REXCVAR_GET(movie_sides);
      if (frame_wide_ > 1.01f && (sides == 1 || sides == 2)) {
        bink.screen_size[3] = float(sides);  // 1 blurred, 2 aurora (bink.vert / bink.frag)
        dfn.vkCmdPushConstants(cmd, draw_layout_,
                               VK_SHADER_STAGE_VERTEX_BIT | VK_SHADER_STAGE_FRAGMENT_BIT, 0,
                               sizeof(bink), &bink);
        if (indices) {
          dfn.vkCmdDrawIndexed(cmd, d.index_count, 1, d.mesh ? 0 : d.first_index, 0, 0);
        } else {
          dfn.vkCmdDraw(cmd, d.vertex_count, 1, 0, 0);
        }
        bink.screen_size[3] = 0.0f;
      }
      dfn.vkCmdPushConstants(cmd, draw_layout_,
                             VK_SHADER_STAGE_VERTEX_BIT | VK_SHADER_STAGE_FRAGMENT_BIT, 0,
                             sizeof(bink), &bink);
    } else {
      SimpleParams params{};
      std::memcpy(params.mvp, d.mvp, sizeof(params.mvp));
      // WIDESCREEN: a flat full-screen quad (fades to / from black, dimmed
      // backgrounds) is laid out for the game's 16:9 only: stretched to the
      // whole wide picture (CoversGameScreen).
      if (frame_wide_ > 1.001f && CoversGameScreen(frame, d)) {
        params.mvp[0] *= frame_wide_;
        params.mvp[4] *= frame_wide_;
        params.mvp[8] *= frame_wide_;
        params.mvp[12] *= frame_wide_;
      }
      params.tint_fade[0] = d.tint[0];
      params.tint_fade[1] = d.tint[1];
      params.tint_fade[2] = d.tint[2];
      params.tint_fade[3] = d.fade;
      params.texture_size_fog_range[0] = p.texture_width;
      params.texture_size_fog_range[1] = p.texture_height;
      params.texture_size_fog_range[2] = d.fog_start;
      params.texture_size_fog_range[3] = d.fog_end;
      params.alpha_ref_fog_colour[0] = d.alpha_ref;
      params.alpha_ref_fog_colour[1] = d.fog_colour[0];
      params.alpha_ref_fog_colour[2] = d.fog_colour[1];
      params.alpha_ref_fog_colour[3] = d.fog_colour[2];
      params.flags[0] = SimpleFlagsOf(d);
      params.flags[1] = d.alpha_func;
      params.flags[2] = d.see_through;
      params.flags[3] = d.hole;
      dfn.vkCmdPushConstants(cmd, draw_layout_,
                             VK_SHADER_STAGE_VERTEX_BIT | VK_SHADER_STAGE_FRAGMENT_BIT, 0,
                             sizeof(params), &params);
    }
    // debug_gpu_slowdown N: each draw N times = this renderer as heavy as on
    // a GPU N times slower, with every kind of draw in the same proportion
    // (a fast PC can feel what a weak card feels: issue #42). DEBUG ONLY:
    // repeated see-through draws add up (glows brighter, shadows wrong).
    // Resolves are never repeated (some clear their source after copying).
    const int repeat = std::clamp(REXCVAR_GET(debug_gpu_slowdown), 1, 16);
    if (listing) {
      const VkExtent2D e = render_targets_->pass_extent();
      gpu_listing_.BeginSamples(cmd, uint32_t(ci), double(e.width) * e.height * double(std::max<uint32_t>(p.samples, 1)));
    }
    for (int r = 0; r < repeat; ++r) {
      if (indices) {
        dfn.vkCmdDrawIndexed(cmd, d.index_count, 1, d.mesh ? 0 : d.first_index, 0, 0);
      } else {
        dfn.vkCmdDraw(cmd, d.vertex_count, 1, 0, 0);
      }
    }
    if (listing) gpu_listing_.EndSamples(cmd, uint32_t(ci));
  }
  if (layer_active) finish_layer();
  render_targets_->EndPass(cmd);
  if (listing && before != UINT32_MAX) gpu_listing_.After(cmd, before);
  mark("frame copy");

  // 5. The finished picture: what EndFrame resolved into the frontbuffer
  //    (our image standing for that texture, filled by the resolves above,
  //    strip by strip while tiling), copied into our frame image for the
  //    present pass. Not the resolve's source surface: the movies' EndFrame
  //    clears it right after the copy (findings/11). A frame without a
  //    frontbuffer resolve keeps the previous picture.
  native::GuestTexture frontbuffer;
  for (const native::ResolveCommand& r : frame.resolves) {
    if (r.frontbuffer) {
      frontbuffer = r.dest;
    }
  }
  // The plan's way: no copy, the image itself is kept (KeepPicture; whoever
  // draws next takes another one).
  if ((level == native::PlanLevel::kFull || check_targets_) &&
      render_targets_->KeepPicture(frontbuffer, frame_width_, frame_height_)) {
    return;
  }
  if (render_targets_->CopyToImage(frontbuffer, frame_image_, frame_layout_, frame_width_,
                                   frame_height_, cmd)) {
    render_targets_->DropPicture();
    frame_layout_ = VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL;
  } else if (frame_layout_ == VK_IMAGE_LAYOUT_UNDEFINED) {
    // Nothing shown yet: start from black, in the layout the present pass samples.
    VkImageMemoryBarrier barrier{VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER};
    barrier.dstAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT;
    barrier.oldLayout = VK_IMAGE_LAYOUT_UNDEFINED;
    barrier.newLayout = VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL;
    barrier.srcQueueFamilyIndex = barrier.dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
    barrier.image = frame_image_;
    barrier.subresourceRange = rex::ui::vulkan::util::InitializeSubresourceRange();
    dfn.vkCmdPipelineBarrier(cmd, VK_PIPELINE_STAGE_TOP_OF_PIPE_BIT,
                             VK_PIPELINE_STAGE_TRANSFER_BIT, 0, 0, nullptr, 0, nullptr, 1,
                             &barrier);
    const VkClearColorValue black{{0.0f, 0.0f, 0.0f, 1.0f}};
    dfn.vkCmdClearColorImage(cmd, frame_image_, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, &black, 1,
                             &barrier.subresourceRange);
    barrier.srcAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT;
    barrier.dstAccessMask = VK_ACCESS_SHADER_READ_BIT;
    barrier.oldLayout = VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL;
    barrier.newLayout = VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL;
    dfn.vkCmdPipelineBarrier(cmd, VK_PIPELINE_STAGE_TRANSFER_BIT,
                             VK_PIPELINE_STAGE_FRAGMENT_SHADER_BIT, 0, 0, nullptr, 0, nullptr, 1,
                             &barrier);
    frame_layout_ = VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL;
  }

}

// WHERE A FRAME IS PREPARED (2026-12-28, findings/57 s.22). Preparing = every
// draw's textures, buffers and pipeline looked up, new ones uploaded: 0.2 ms, 8 %
// of the main thread at high frame rates. Nearly always it finds everything as
// it was and reads nothing of the game's memory, so it can run beside the
// game's next frame. It can NOT when something has to be read that the next
// frame may overwrite:
//   - watched memory was written during this frame (WriteWatch::Cut);
//   - the last frame used something without a watch (just changed: hashed every
//     frame for a while; or memory that can't be watched);
//   - a movie frame, or a picture of the port's own that was made anew;
//   - a photo or a debug mode wants the frame right away.
// What the game writes later counts for the next frame (the cut). Left: a texture
// or mesh met for the first time is read a moment later than before.
bool NativeRenderer::PrepareCanWait() {
  // (Both cuts always: `|` on purpose.)
  const bool wrote = texture_cache_->Cut() | buffer_cache_->Cut();
  const bool unwatched = (texture_cache_->TakeUnwatched() | buffer_cache_->TakeUnwatched()) != 0;
  kept_wrote_ += wrote;
  kept_unwatched_ += unwatched;
  if (wrote || unwatched || !REXCVAR_GET(native_prepare_on_thread) || !REXCVAR_GET(native_record_thread) ||
      native::ab_capture::NeedsSameFrame() || check_targets_ || REXCVAR_GET(debug_frame_plan_check) ||
      REXCVAR_GET(debug_native_emulated_resolves) || !REXCVAR_GET(debug_native_write_watch)) {
    return false;
  }
  uint64_t own = own_pictures_seen_;
  bool movie = false;
  for (const native::DrawCommand& d : pass_frame_.draws) {
    movie = movie || d.material == native::Material::kBink;
    own = std::max<uint64_t>(own, d.texture.revision);
  }
  return !movie && std::exchange(own_pictures_seen_, own) == own;
}

// The frame's slot, on the game's thread: waiting for the GPU belongs here, so
// the game's next frame starts after it (WaitForTheGpu).
void NativeRenderer::BeginSlot() {
  const VulkanDevice::Functions& dfn = device_->functions();
  const VkDevice device = device_->device();

  // Reuse the oldest slot, once the GPU is done with it.
  slot_index_ = (slot_index_ + 1) % kFramesInFlight;
  FrameSlot& slot = slots_[slot_index_];
  {
    const CostClock::time_point start = CostClock::now();
    tracker_->AwaitSubmissionCompletion(slot.submission);
    const double waited = MsSince(start);
    cost_.gpu_wait_ms += waited;
    performance_report::NoteGpuWait(waited);
    NoteAnswer(slot, waited);
  }
  slot.started = next_started_;
  // That slot's last frame is done: its GPU times can be read (gpu_profiler.h).
  gpu_profiler_.Collect(slot_index_);
  gpu_listing_.Collect(slot_index_);
  ComparePlanCheck(plan_checks_[slot_index_]);
  dfn.vkResetCommandPool(device, slot.pool, 0);
  dfn.vkResetDescriptorPool(device, slot.descriptor_pool, 0);
  const uint64_t completed = tracker_->UpdateAndGetCompletedSubmission();
  completed_at_prepare_ = completed;
}

bool NativeRenderer::PrepareFrame() {
  const VulkanDevice::Functions& dfn = device_->functions();
  FrameSlot& slot = slots_[slot_index_];
  const uint64_t completed = completed_at_prepare_;
  scene_ = SceneState{};
  {
    CostTimer timer(cost_.textures_ms);
    texture_cache_->BeginFrame(completed);
  }
  {
    CostTimer timer(cost_.buffers_ms);
    buffer_cache_->BeginFrame(completed);
  }
  render_targets_->BeginFrame(completed);
  render_targets_->SetScale(frame_scale_, frame_wide_);
  // debug_frame_plan_check: the second set of surfaces, while it's on.
  if (REXCVAR_GET(debug_frame_plan_check)) {
    if (!check_targets_) {
      check_targets_ = std::make_unique<native::RenderTargets>(device_, kFrameFormat, depth_format_);
      check_warm_up_ = kCheckWarmUp;
      if (!check_targets_->Initialize()) check_targets_.reset();
    }
    if (check_targets_) {
      check_targets_->BeginFrame(completed);
      check_targets_->SetScale(frame_scale_, frame_wide_);
    }
  } else if (check_targets_) {
    tracker_->AwaitAllSubmissionsCompletion();
    check_targets_.reset();
  }
  if ((frame_width_ != out_width_ || frame_height_ != out_height_) &&
      !ResizeFrameImage(out_width_, out_height_)) {
    return false;
  }
  vertex_pool_->Reclaim(completed);
  uniform_pool_->Reclaim(completed);
  // The tracker's current index is the one this submission's fence completes.
  const uint64_t submission = tracker_->GetCurrentSubmission();

  VkCommandBufferBeginInfo begin{VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO};
  begin.flags = VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT;
  dfn.vkBeginCommandBuffer(slot.cmd, &begin);
  // GPU timing: the prepared half (texture + buffer uploads, copies) first.
  gpu_profiler_.BeginFrame(slot.cmd, slot_index_, "uploads");
  scene_.cmd = slot.cmd;
  scene_.submission = submission;

  // First frame only: fill the 1x1 white texture.
  if (!white_ready_) {
    VkImageMemoryBarrier barrier{VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER};
    barrier.dstAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT;
    barrier.oldLayout = VK_IMAGE_LAYOUT_UNDEFINED;
    barrier.newLayout = VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL;
    barrier.srcQueueFamilyIndex = barrier.dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
    barrier.image = white_image_;
    barrier.subresourceRange = rex::ui::vulkan::util::InitializeSubresourceRange();
    dfn.vkCmdPipelineBarrier(slot.cmd, VK_PIPELINE_STAGE_TOP_OF_PIPE_BIT,
                             VK_PIPELINE_STAGE_TRANSFER_BIT, 0, 0, nullptr, 0, nullptr, 1,
                             &barrier);
    VkClearColorValue white{{1.0f, 1.0f, 1.0f, 1.0f}};
    VkImageSubresourceRange range = rex::ui::vulkan::util::InitializeSubresourceRange();
    dfn.vkCmdClearColorImage(slot.cmd, white_image_, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, &white,
                             1, &range);
    barrier.srcAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT;
    barrier.dstAccessMask = VK_ACCESS_SHADER_READ_BIT;
    barrier.oldLayout = VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL;
    barrier.newLayout = VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL;
    dfn.vkCmdPipelineBarrier(slot.cmd, VK_PIPELINE_STAGE_TRANSFER_BIT,
                             VK_PIPELINE_STAGE_FRAGMENT_SHADER_BIT, 0, 0, nullptr, 0, nullptr, 1,
                             &barrier);
    white_ready_ = true;
  }

  // The game's display gamma, for the present pass.
  UpdateGammaRamp(slot.cmd, submission);

  // 1. Our frame, first half: uploads, descriptor sets, pipelines.
  PrepareScene(slot.cmd, submission, slot.descriptor_pool);
  return true;
}

// 3D CUTSCENES IN A WIDE PICTURE (2026-12-09, the `movie_sides` setting):
// while the front end is in a cutscene or camera-shot state (Frontend.bfig
// node 517 and everything under it, 518..729: the per-level nis_* / cam_*
// groups; same test as split_screen's InCinematic), the present pass covers
// the picture's sides with the movies' look, so the cutscene shows its
// original 16:9 framing. The sides fade in / out over kSidesFadeS (no hard
// cut when a cutscene starts mid-play). Decided here, on the game thread,
// with the frame; the record thread reads the pass_* copies.
// THE CINEMA BARS of a 3D cutscene (2026-12-13, a playtest: in a wide
// picture the narrowed cutscene still had the game's black bars above and
// below): the game draws them as two black, untextured 6-vertex quads of the
// simple material, each the full width and 360 game pixels tall, sliding in
// from off screen until 60 px of each show (draw list: rects -5 -300 1285 60
// and -5 660 1285 1020). Their inner edges in `frame` (v 0..1), or 0 / 1
// when a bar isn't drawn.
namespace {
std::atomic<bool> g_cinema_frame_shown{false};
}  // namespace
bool native::CinemaFrameShown() { return g_cinema_frame_shown.load(std::memory_order_relaxed); }

static void CinemaBars(const native::Frame& frame, float* top, float* bottom) {
  *top = 0.0f;
  *bottom = 1.0f;
  const uint8_t* bytes = reinterpret_cast<const uint8_t*>(frame.vertex_data.data());
  const size_t size = frame.vertex_data.size() * 4;
  for (const native::DrawCommand& d : frame.draws) {
    if (d.mesh || d.textured || d.material != native::Material::kSimple || d.vertex_count != 6 ||
        !d.layout.stride || d.layout.colour == native::VertexLayout::kAbsent) {
      continue;
    }
    float x0 = 1e9f, y0 = 1e9f, x1 = -1e9f, y1 = -1e9f;
    bool black = true;
    for (uint32_t v = 0; v < 6 && black; ++v) {
      const size_t at = size_t(d.vertex_offset) + size_t(v) * d.layout.stride;
      if (at + d.layout.stride > size) {
        black = false;
        break;
      }
      float p[3];
      uint32_t colour = 0;
      std::memcpy(p, bytes + at, 12);
      std::memcpy(&colour, bytes + at + d.layout.colour, 4);
      black = colour == 0xFF000000u || colour == 0x000000FFu;  // opaque black (either byte order)
      float c[4];
      for (int r = 0; r < 4; ++r) c[r] = d.mvp[r] * p[0] + d.mvp[4 + r] * p[1] + d.mvp[8 + r] * p[2] + d.mvp[12 + r];
      if (c[3] <= 0.0f) {
        black = false;
        break;
      }
      const float sx = 0.5f + 0.5f * c[0] / c[3], sy = 0.5f - 0.5f * c[1] / c[3];  // 0..1 of our frame
      x0 = std::min(x0, sx), y0 = std::min(y0, sy), x1 = std::max(x1, sx), y1 = std::max(y1, sy);
    }
    // Full width, one edge off screen, the other within the outer quarter.
    if (!black || x0 > 0.0f || x1 < 1.0f) continue;
    if (y0 <= 0.0f && y1 > 0.0f && y1 < 0.25f) *top = std::max(*top, y1);
    if (y1 >= 1.0f && y0 < 1.0f && y0 > 0.75f) *bottom = std::min(*bottom, y0);
  }
}

void NativeRenderer::UpdateCutsceneSides() {
  constexpr float kSidesFadeS = 0.25f;
  const int32_t state = fight_tree::CurrentFrontEnd().state;
  const bool cinematic = state >= 517 && state <= 729;
  const int style = std::clamp(int(REXCVAR_GET(movie_sides)), 0, 2);
  const auto now = std::chrono::steady_clock::now();
  float dt = sides_last_ == std::chrono::steady_clock::time_point{}
                 ? 0.0f
                 : std::chrono::duration<float>(now - sides_last_).count();
  sides_last_ = now;
  dt = std::clamp(dt, 0.0f, 0.1f);
  const float target = cinematic && style > 0 && frame_wide_ > 1.001f ? 1.0f : 0.0f;
  const float step = dt / kSidesFadeS;
  sides_amount_ = target > sides_amount_ ? std::min(target, sides_amount_ + step)
                                         : std::max(target, sides_amount_ - step);
  if (style > 0) sides_style_ = style;  // (kept while fading out after a switch to Black)
  if (style == 0 && sides_amount_ <= 0.0f) sides_style_ = 0;
  if (cinematic != sides_logged_cinematic_) {
    sides_logged_cinematic_ = cinematic;
    if (frame_wide_ > 1.001f) {
      REXLOG_INFO("NativeRenderer: 3D cutscene {} (front end state {}): sides {}", cinematic ? "starts" : "ends",
                  state, style == 2 ? "aurora" : style == 1 ? "blurred" : "off (wide picture)");
    }
  }
  // THE CINEMA FRAME: the part between the game's black bars, scaled up to
  // the picture's height (present.frag), so the bars aren't shown and the
  // cutscene fills more of the wide picture; the blurred / aurora sides
  // cover the rest. Never wider than the picture (its height then kept a
  // little taller, a sliver of bar shown). Eased with the sides' fade; the
  // bars' own slide in / out is followed frame by frame.
  float top = 0.0f, bottom = 1.0f;
  if (cinematic && style > 0) CinemaBars(frame_, &top, &bottom);
  if (cinematic) {
    cinema_top_ = top;
    cinema_bottom_ = bottom;
  }
  float height = std::max(cinema_bottom_ - cinema_top_, 1.0f / std::max(frame_wide_, 1.0f));
  const float centre = (cinema_top_ + cinema_bottom_) * 0.5f;
  height = 1.0f + (height - 1.0f) * sides_amount_;
  pass_sides_wide_ = frame_wide_;
  pass_sides_style_ = sides_style_;
  pass_sides_amount_ = sides_amount_;
  pass_sides_height_ = height;
  g_cinema_frame_shown.store(sides_amount_ > 0.5f && height < 0.99f, std::memory_order_relaxed);
  pass_sides_top_ = std::clamp(0.5f + (centre - 0.5f) * sides_amount_ - height * 0.5f, 0.0f, 1.0f - height);
}

bool NativeRenderer::RecordAndSubmit(VulkanPresenter::VulkanGuestOutputRefreshContext& context) {
  const VulkanDevice::Functions& dfn = device_->functions();
  FrameSlot& slot = slots_[slot_index_];
  const uint64_t submission = scene_.submission;

  VkFramebuffer present_framebuffer = GetPresentFramebuffer(context.image_version(),
                                                            context.image_view());
  if (!present_framebuffer) {
    return false;  // (RefreshAndSubmit then submits the prepared half alone)
  }

  // 1. Our frame, second half: the game's commands in order.
  RecordPasses(slot.cmd);
  if (check_targets_) RecordPlanCheck(slot.cmd);

  gpu_listing_.After(slot.cmd, uint32_t(pass_frame_.commands.size()));  // the frame copy

  // The finished picture: the image the game drew it in (KeepPicture), or our
  // copy of it. The slot's last frame is done, so its set may change.
  VkImageView picture = render_targets_->PictureView(slot.cmd);
  if (!picture) picture = frame_view_;
  if (present_views_[slot_index_] != picture) {
    present_views_[slot_index_] = picture;
    const VkDescriptorImageInfo image_desc{present_sampler_, picture, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL};
    VkWriteDescriptorSet write{VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET};
    write.dstSet = present_sets_[slot_index_];
    write.dstBinding = 0;
    write.descriptorCount = 1;
    write.descriptorType = VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER;
    write.pImageInfo = &image_desc;
    dfn.vkUpdateDescriptorSets(device_->device(), 1, &write, 0, nullptr);
  }

  // 2. Present: sample our frame into the presenter's image.
  gpu_profiler_.Mark(slot.cmd, "present (sharpening, sides, gamma)");
  const VkViewport viewport{0.0f, 0.0f, float(out_width_), float(out_height_), 0.0f, 1.0f};
  const VkRect2D scissor{{0, 0}, {out_width_, out_height_}};
  VkRenderPassBeginInfo present_begin{VK_STRUCTURE_TYPE_RENDER_PASS_BEGIN_INFO};
  present_begin.renderPass = present_pass_;
  present_begin.framebuffer = present_framebuffer;
  present_begin.renderArea = scissor;
  dfn.vkCmdBeginRenderPass(slot.cmd, &present_begin, VK_SUBPASS_CONTENTS_INLINE);
  dfn.vkCmdSetViewport(slot.cmd, 0, 1, &viewport);
  dfn.vkCmdSetScissor(slot.cmd, 0, 1, &scissor);
  dfn.vkCmdBindPipeline(slot.cmd, VK_PIPELINE_BIND_POINT_GRAPHICS, present_pipeline_);
  dfn.vkCmdBindDescriptorSets(slot.cmd, VK_PIPELINE_BIND_POINT_GRAPHICS, present_layout_, 0, 1,
                              &present_sets_[slot_index_], 0, nullptr);
  // SHARPENING (the `sharpening` setting, findings/41): its strength for the
  // contrast-adaptive filter in present.frag; 0 = off (the plain copy).
  constexpr float kSharpness[4] = {0.0f, 0.3f, 0.6f, 1.0f};
  PresentPushConstants push;
  push.sharpness = kSharpness[std::clamp(int(REXCVAR_GET(sharpening)), 0, 3)];
  // COLOUR BLINDNESS (findings/64): the daltonisation's mode and strength,
  // read every frame, so the Options rows change the picture at once.
  push.cvd_mode = std::clamp(int(REXCVAR_GET(colourblindness_mode)), 0, 8);
  push.intensity = std::clamp(int(REXCVAR_GET(colourblindness_intensity)), 0, 100) / 100.0f;
  // 3D CUTSCENES (movie_sides): the sides' look, decided with the frame
  // (UpdateCutsceneSides, game thread).
  push.sides_wide = pass_sides_wide_;
  push.sides_style = pass_sides_style_;
  push.sides_amount = pass_sides_amount_;
  push.sides_top = pass_sides_top_;
  push.sides_height = pass_sides_height_;
  dfn.vkCmdPushConstants(slot.cmd, present_layout_, VK_SHADER_STAGE_FRAGMENT_BIT, 0,
                         sizeof(push), &push);
  dfn.vkCmdDraw(slot.cmd, 3, 1, 0, 0);
  dfn.vkCmdEndRenderPass(slot.cmd);
  gpu_listing_.After(slot.cmd, uint32_t(pass_frame_.commands.size() + 1));  // the present pass
  gpu_profiler_.EndFrame(slot.cmd);

  // Submit (the prepared half and this one: one command buffer).
  if (!(scene_.submitted = true, SubmitCommands(slot, submission))) {
    return false;
  }
  for (PresentFramebuffer& fb : present_framebuffers_) {
    if (fb.framebuffer == present_framebuffer) {
      fb.last_submission = submission;
    }
  }
  context.SetIs8bpc(true);  // our frame is 8 bits per channel
  return true;
}

// --- debug_frame_plan_check (native_renderer.h, plan_checks_) -------------------
// The frame once more, every command as the game gives it, on its own
// surfaces; then both finished pictures into memory the CPU can read. A
// comparison of two photos can't do this job: even a frozen scene animates
// (water, glows), so two photos of the same frame number differ by themselves.

void NativeRenderer::RecordPlanCheck(VkCommandBuffer cmd) {
  std::swap(render_targets_, check_targets_);
  recording_check_ = true;
  RecordPasses(cmd);
  recording_check_ = false;
  std::swap(render_targets_, check_targets_);
  PlanCheck& check = plan_checks_[slot_index_];
  check.filled = false;
  if (check_warm_up_ > 0) {
    // (The second set of surfaces starts empty; pictures the game carries
    // over from earlier frames need a moment to be there too.)
    --check_warm_up_;
    return;
  }
  if (!EnsurePlanCheck(check, frame_width_, frame_height_)) return;
  if (!render_targets_->CopyPictureTo(check.buffer[0], cmd) || !check_targets_->CopyPictureTo(check.buffer[1], cmd)) {
    return;  // (no picture kept: level below 2, or nothing shown yet)
  }
  VkMemoryBarrier barrier{VK_STRUCTURE_TYPE_MEMORY_BARRIER};
  barrier.srcAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT;
  barrier.dstAccessMask = VK_ACCESS_HOST_READ_BIT;
  device_->functions().vkCmdPipelineBarrier(cmd, VK_PIPELINE_STAGE_TRANSFER_BIT, VK_PIPELINE_STAGE_HOST_BIT, 0, 1,
                                            &barrier, 0, nullptr, 0, nullptr);
  check.filled = true;
  check.commands = uint32_t(pass_frame_.commands.size());
  check.frame = pass_frame_.number;
}

bool NativeRenderer::EnsurePlanCheck(PlanCheck& check, uint32_t width, uint32_t height) {
  if (check.buffer[0] && check.width == width && check.height == height) return true;
  DestroyPlanCheck(check);
  const VkDeviceSize size = VkDeviceSize(width) * height * 4;
  for (int i = 0; i < 2; ++i) {
    void* mapping = nullptr;
    if (!rex::ui::vulkan::util::CreateDedicatedAllocationBuffer(
            device_, size, VK_BUFFER_USAGE_TRANSFER_DST_BIT, rex::ui::vulkan::util::MemoryPurpose::kReadback,
            check.buffer[i], check.memory[i]) ||
        device_->functions().vkMapMemory(device_->device(), check.memory[i], 0, VK_WHOLE_SIZE, 0, &mapping) !=
            VK_SUCCESS) {
      DestroyPlanCheck(check);
      return false;
    }
    check.mapping[i] = static_cast<const uint8_t*>(mapping);
  }
  check.width = width;
  check.height = height;
  return true;
}

void NativeRenderer::DestroyPlanCheck(PlanCheck& check) {
  const VulkanDevice::Functions& dfn = device_->functions();
  for (int i = 0; i < 2; ++i) {
    if (check.buffer[i]) dfn.vkDestroyBuffer(device_->device(), check.buffer[i], nullptr);
    if (check.memory[i]) dfn.vkFreeMemory(device_->device(), check.memory[i], nullptr);
  }
  check = PlanCheck{};
}

void NativeRenderer::ComparePlanCheck(PlanCheck& check) {
  if (!check.filled) return;
  check.filled = false;
  ++checked_frames_;
  const size_t bytes = size_t(check.width) * check.height * 4;
  if (std::memcmp(check.mapping[0], check.mapping[1], bytes) == 0) return;
  // Where, how many and how much (the fourth byte, alpha, isn't shown).
  uint32_t worst = 0, x0 = check.width, y0 = check.height, x1 = 0, y1 = 0;
  uint64_t pixels = 0;
  for (uint32_t y = 0; y < check.height; ++y) {
    const uint8_t* a = check.mapping[0] + size_t(y) * check.width * 4;
    const uint8_t* b = check.mapping[1] + size_t(y) * check.width * 4;
    if (std::memcmp(a, b, size_t(check.width) * 4) == 0) continue;
    for (uint32_t x = 0; x < check.width; ++x) {
      uint32_t most = 0;
      for (int c = 0; c < 3; ++c) most = std::max(most, uint32_t(std::abs(int(a[x * 4 + c]) - int(b[x * 4 + c]))));
      if (!most) continue;
      ++pixels;
      worst = std::max(worst, most);
      x0 = std::min(x0, x), y0 = std::min(y0, y), x1 = std::max(x1, x), y1 = std::max(y1, y);
    }
  }
  if (!pixels) return;
  // THE DRIVER'S ROUNDING, not a mistake of the plan: averaging the two
  // samples of an anti-aliased edge rounds a few pixels per frame 1/255 up or
  // down depending on the copied rectangle (seen on an NVIDIA card: 3-10
  // pixels just left of the third strip; gone when the strips stay apart).
  if (worst <= 1 && pixels <= 500) {
    ++checked_rounding_;
    return;
  }
  ++checked_wrong_;
  checked_worst_ = std::max(checked_worst_, worst);
  if (checked_wrong_ <= 40 || checked_wrong_ % 200 == 0) {
    REXLOG_WARN("NativeRenderer: FRAME PLAN CHECK: frame {} ({} commands) differs: {} pixels, at most {}/255, within "
                "({},{})-({},{}) of {}x{}",
                check.frame, check.commands, pixels, worst, x0, y0, x1, y1, check.width, check.height);
  }
}

void NativeRenderer::SubmitPrepared() {
  // The passes aren't recorded (nothing to present into), but the uploads
  // the first half recorded are: the caches count them as done.
  scene_.submitted = true;
  SubmitCommands(slots_[slot_index_], scene_.submission);
}

bool NativeRenderer::SubmitCommands(FrameSlot& slot, uint64_t submission) {
  const VulkanDevice::Functions& dfn = device_->functions();
  if (dfn.vkEndCommandBuffer(slot.cmd) != VK_SUCCESS) {
    return false;
  }
  // The frame's immediate geometry, reserved by PrepareScene (SceneState).
  for (const SceneState::PendingCopy& c : scene_.copies) std::memcpy(c.to, c.from, c.bytes);
  scene_.copies.clear();
  // Upload data (vertices, texture pixels) must be visible before the GPU runs.
  vertex_pool_->FlushWrites();
  uniform_pool_->FlushWrites();
  texture_cache_->FlushUploads();
  buffer_cache_->FlushUploads();

  // Submit on the graphics queue the presenter requires.
  {
    auto fence = tracker_->AcquireFenceToAdvanceSubmission();
    const VulkanDevice::Queue::Acquisition queue =
        device_->AcquireQueue(device_->queue_family_graphics_compute(), 0);
    VkSubmitInfo submit{VK_STRUCTURE_TYPE_SUBMIT_INFO};
    submit.commandBufferCount = 1;
    submit.pCommandBuffers = &slot.cmd;
    if (dfn.vkQueueSubmit(queue.queue(), 1, &submit, fence.fence()) != VK_SUCCESS) {
      fence.SubmissionFailedOrDropped();
      return false;
    }
  }
  slot.submission = submission;
  return true;
}
