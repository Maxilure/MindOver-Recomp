// =============================================================================
// native/frame_plan.h -- look at the whole frame first, then do only what shows
// =============================================================================
//
// WHY (2026-12-23, docs/findings/73). The game's command list is written for
// the Xbox 360: 10 MB of very fast memory (EDRAM) that every picture must be
// copied OUT of before anything can read it ("resolve"). Copying costs that
// console next to nothing. On a PC it costs a whole trip of the picture
// through the graphics memory, and small graphics cards have very little
// memory speed. Timing every command of a frame on Wumpa Island (console
// `gpu frame`) showed the world itself is about a THIRD of the GPU's work;
// most of the rest is the Xbox's housekeeping: 11 full-screen copies, a
// full-screen shadow pass for a shadow the size of Crash, a full-screen quad
// that only moves the picture from one surface to another.
//
// We have the whole frame in our hands before the GPU sees any of it, which
// the game never had. So this file reads the command list once forwards and
// once backwards and works out, per command, whether anything on the screen
// depends on it, and for which PART of the screen. The result is exactly the
// same picture (console `flag debug_frame_plan_check true` draws every frame
// both ways and compares every pixel).
//
// WHAT IT DECIDES (CommandPlan, one per command)
//   JOIN      The Xbox draws in three strips, so every copy comes three
//             times, 448 pixels wide. One copy instead.
//   SHARE     A copy of a whole single-sample picture: no copy. The texture
//             simply refers to the surface's image from now on; whoever
//             writes into one of them next takes a fresh image
//             (render_targets.h, "SHARED IMAGES"). The same for the
//             full-screen quad that carries the picture onto the
//             post-processing surface.
//   SKIP      Nothing visible reads the result: repeated copies, copies
//             overwritten before anyone looks, draws into a picture nobody
//             uses, the shadow pass when no shadow is on screen.
//   REGION    Only a part is read: the copy or draw is limited to it. The
//             reflection is only needed where the water is, the depth copy
//             where the soft sprites are, the shadow pass where a shadow
//             volume touched the stencil (elsewhere the pass multiplies the
//             picture by exactly 1).
//   BEHIND    The game paints the sky first, over the whole screen, and then
//             covers nearly all of it. We draw the solid world first and the
//             sky after it, only into the pixels nothing has touched (depth
//             still at its cleared value). Same pixels, one layer less.
//   WHOLE     A clear of the whole surface (in strips or not) becomes the
//             start of the next render pass (the cheapest clear there is),
//             and a draw that replaces every pixel needs nothing loaded.
//
// HOW THE BACKWARD PASS WORKS. For every surface and every copied texture it
// keeps the region "somebody later still needs". At the frame's end that is
// all of each surface (the next frame may go on drawing over it), nothing of
// a texture unless frames are known to read it across the frame's end. Going
// backwards, a draw or copy into it is needed for that region only, and adds
// what IT reads to the regions of its own sources.
//
// Regions are in 0..1 of the picture, from the top left; one rectangle each
// (a union grows it). Everything unknown counts as "all of it": the plan may
// do too much, never too little.
//
// THREAD: built and used on the record thread (reads only the frame's copy).
// =============================================================================
#pragma once

#include <algorithm>
#include <array>
#include <cstdint>
#include <unordered_map>
#include <vector>

#include "frame.h"

namespace native {

// A part of the picture, 0..1 from its top left. Empty by default.
struct Region {
  float x0 = 1.0f, y0 = 1.0f, x1 = 0.0f, y1 = 0.0f;

  static Region All() { return {0.0f, 0.0f, 1.0f, 1.0f}; }
  bool empty() const { return !(x1 > x0 && y1 > y0); }
  bool all() const { return x0 <= 0.0f && y0 <= 0.0f && x1 >= 1.0f && y1 >= 1.0f; }
  void Add(const Region& o) {
    if (o.empty()) return;
    if (empty()) {
      *this = o;
      return;
    }
    x0 = std::min(x0, o.x0), y0 = std::min(y0, o.y0);
    x1 = std::max(x1, o.x1), y1 = std::max(y1, o.y1);
  }
  Region Clip(const Region& o) const {
    return {std::max(x0, o.x0), std::max(y0, o.y0), std::min(x1, o.x1), std::min(y1, o.y1)};
  }
  // Grown by `dx` / `dy` on every side and kept inside the picture.
  Region Grown(float dx, float dy) const {
    if (empty()) return *this;
    return Region{x0 - dx, y0 - dy, x1 + dx, y1 + dy}.Clip(All());
  }
};

// Which copy a draw's texture slot reads (RenderTargets::FindTexture).
struct CopyRead {
  enum Kind : uint8_t { kNone, kColour, kDepth, kStencil };
  Kind kind = kNone;
  uint32_t key = 0;       // RenderTargets' texture key
  bool clamped = true;    // the sampler clamps at the picture's edges
};

struct CommandPlan {
  enum class Do : uint8_t {
    kRun,             // as the game asks (maybe only `region`)
    kSkip,            // nothing visible depends on it
    kShareToTexture,  // copy: the texture refers to the surface's image
    kShareToSurface,  // draw: the surface refers to the texture's image
  };
  Do action = Do::kRun;
  const char* why = "";      // a skip's reason (console `gpu frame`)
  Region region = Region::All();          // the part that is needed
  Region stencil_region = Region::All();  // depth copies: ... of the stencil half
  bool overwrites = false;   // draw: replaces every pixel of its colour surface
  bool whole = false;        // clear: the rectangles cover the whole surface
  bool behind = false;       // draw: moved behind the solid world (BEHIND): only where the depth is still 0
  bool poison = false;       // a copy left out because nobody reads it (the check fills it with garbage)
  ResolveCommand resolve;    // copies: the strips joined
};

// What the plan has to know about the images (RenderTargets).
class PlanImages {
 public:
  virtual ~PlanImages() = default;
  struct Size {
    uint32_t width = 0, height = 0;
    uint32_t samples = 1;
    bool operator==(const Size& o) const { return width == o.width && height == o.height && samples == o.samples; }
  };
  virtual Size SurfaceSize(uint32_t guest) const = 0;
  struct CopyTarget {
    bool exists = false;
    uint32_t key = 0;       // = CopyRead::key of the draws sampling it
    Size size;
    bool whole = false;     // the rectangle covers all of the texture
    bool from_whole = false;  // ... and is all of the source surface, same size
  };
  virtual CopyTarget TargetOfCopy(const ResolveCommand& r) const = 0;
  // Our pixels per game pixel, sideways and down (render scale, widescreen).
  virtual float PixelsPerGameX() const = 0;
  virtual float PixelsPerGameY() const = 0;
};

// How much the plan may do (setting native_frame_plan).
enum class PlanLevel : int {
  kNone = 0,    // every command as the game gives it (the reference picture)
  kCopies = 1,  // only the copies: strips joined, repeated and unread ones skipped
  kFull = 2,    // everything above
};

class FramePlan {
 public:
  // The draws as the renderer prepared them.
  struct Draw {
    bool drawn = false;                 // it has a pipeline
    std::array<CopyRead, 9> reads{};    // per texture slot
  };

  // Plans `frame` (`draws`: one per frame.draws).
  void Build(const Frame& frame, const std::vector<Draw>& draws, const PlanImages& images, PlanLevel level);

  const CommandPlan& operator[](size_t command) const { return commands_[command]; }
  size_t size() const { return commands_.size(); }
  // The order to run the commands in (indices; the game's, but for BEHIND).
  const std::vector<uint32_t>& order() const { return order_; }

  // Counts since the last Take (the renderer's periodic log line).
  struct Stats {
    uint64_t frames = 0, joined = 0, repeated = 0, unread = 0, shared = 0, draws_skipped = 0;
    uint64_t copies_run = 0, copies_partial = 0, moved = 0;
    double copy_area = 0;  // sum of the copied parts (1 = a whole picture)
  };
  Stats TakeStats() {
    const Stats s = stats_;
    stats_ = {};
    return s;
  }
  // Textures read before this frame wrote them, for the first time, although
  // the last copy into them had been cut (a wrong picture for one frame; from
  // then on they are kept whole). Never seen so far; logged if it happens.
  std::vector<uint32_t> TakeSurprises() { return std::move(surprises_); }

 private:
  // Where a draw's triangles land: on the surface (its viewport applied) and
  // in "screen" coordinates (what the shaders look copies up with).
  struct Bounds {
    Region surface, screen;
  };
  Bounds BoundsOf(const Frame& frame, const DrawCommand& d, const PlanImages::Size& size,
                  const PlanImages& images);
  // A quad covering every pixel; `identity` too = its texture lands on it
  // pixel for pixel, unchanged.
  void FullScreenQuad(const Frame& frame, const DrawCommand& d, const PlanImages::Size& size,
                      const PlanImages& images, bool& covers, bool& identity) const;

  // Fills order_ (the last step of Build).
  void MoveSkyBehind(const Frame& frame, const std::vector<Draw>& draws);

  std::vector<CommandPlan> commands_;
  std::vector<uint32_t> order_;
  Stats stats_;
  uint64_t frame_number_ = 0;
  // ACROSS FRAMES, per texture (key x kind): the last frame that read it
  // before writing it, and whether its last copy was cut or dropped.
  struct Carry {
    uint64_t read_frame = 0;
    bool cut = false;
  };
  std::unordered_map<uint64_t, Carry> carry_;
  static constexpr uint64_t kCarryFrames = 36000;  // remembered for ~10 minutes
  std::vector<uint32_t> surprises_;
  std::vector<std::array<float, 4>> clip_;  // BoundsOf's transformed vertices
};

}  // namespace native
