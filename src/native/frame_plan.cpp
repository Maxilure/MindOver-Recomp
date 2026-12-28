// =============================================================================
// native/frame_plan.cpp -- see frame_plan.h
// =============================================================================
#include "frame_plan.h"

#include <cmath>
#include <cstring>
#include <unordered_set>

namespace native {
namespace {

// Does the draw change the stencil buffer? (Operations are numbered like
// Vulkan's: 0 = keep.)
bool WritesStencil(const DrawCommand& d) {
  const Stencil& s = d.stencil;
  if (!s.enable || !s.write_mask || !d.targets.depth) return false;
  if (s.fail || s.depth_fail || s.pass) return true;
  return s.two_sided && (s.back_fail || s.back_depth_fail || s.back_pass);
}
bool WritesDepth(const DrawCommand& d) { return d.depth_test && d.depth_write && d.targets.depth; }
// Nothing about the pixel already there (or its depth) decides or enters the
// result, and no pixel can be thrown away: what it covers, it replaces.
bool Opaque(const DrawCommand& d) {
  return !d.blend.enable && (d.colour_mask & 0xF) == 0xF && !d.alpha_test && !d.stencil.enable &&
         (!d.depth_test || !d.targets.depth || d.depth_func == 7);
}

bool SameSurfaceCopy(const ResolveCommand& a, const ResolveCommand& b) {
  return a.source == b.source && a.depth == b.depth && a.dest.fetch == b.dest.fetch &&
         a.sample_select == b.sample_select && a.frontbuffer == b.frontbuffer && a.x0 == b.x0 && a.y0 == b.y0 &&
         a.x1 == b.x1 && a.y1 == b.y1 && a.dest_x == b.dest_x && a.dest_y == b.dest_y;
}

uint64_t CarryKey(uint32_t key, CopyRead::Kind kind) { return uint64_t(key) << 8 | kind; }

}  // namespace

// -----------------------------------------------------------------------------
// Where a draw lands
// -----------------------------------------------------------------------------

// The triangles are cut at the camera's plane and at the picture's four
// edges before measuring, as the GPU cuts them: a river that runs past the
// camera would otherwise measure thousands of screens wide. The near plane is
// left out (it could only make the answer smaller).
FramePlan::Bounds FramePlan::BoundsOf(const Frame& frame, const DrawCommand& d, const PlanImages::Size& size,
                                      const PlanImages& images) {
  const Bounds whole{Region::All(), Region::All()};
  if (d.mesh || !d.layout.stride || !d.vertex_count || !size.width || !size.height ||
      (d.topology != Topology::kTriangleList && d.topology != Topology::kTriangleStrip)) {
    return whole;  // (a mesh's vertices aren't in the frame)
  }
  const uint8_t* bytes = reinterpret_cast<const uint8_t*>(frame.vertex_data.data());
  const size_t byte_count = frame.vertex_data.size() * 4;
  if (size_t(d.vertex_offset) + size_t(d.vertex_count) * d.layout.stride > byte_count) return whole;
  clip_.resize(d.vertex_count);
  for (uint32_t v = 0; v < d.vertex_count; ++v) {
    float p[3];
    std::memcpy(p, bytes + d.vertex_offset + size_t(v) * d.layout.stride, 12);
    for (int r = 0; r < 4; ++r) {
      clip_[v][r] = d.mvp[r] * p[0] + d.mvp[4 + r] * p[1] + d.mvp[8 + r] * p[2] + d.mvp[12 + r];
    }
    if (!std::isfinite(clip_[v][0]) || !std::isfinite(clip_[v][1]) || !std::isfinite(clip_[v][3])) return whole;
  }
  float lo_x = 1e9f, lo_y = 1e9f, hi_x = -1e9f, hi_y = -1e9f;  // in clip x / w, y / w (-1..1)
  auto add = [&](const std::array<float, 4>& c) {
    const float x = c[0] / c[3], y = c[1] / c[3];
    lo_x = std::min(lo_x, x), hi_x = std::max(hi_x, x);
    lo_y = std::min(lo_y, y), hi_y = std::max(hi_y, y);
  };
  constexpr float kEye = 1e-4f;  // the smallest w kept: just in front of the eye
  // How far inside plane `n` a point is (0 = the eye, then left, right, bottom, top).
  auto inside = [](const std::array<float, 4>& c, int n) {
    switch (n) {
      case 0: return c[3] - kEye;
      case 1: return c[3] + c[0];
      case 2: return c[3] - c[0];
      case 3: return c[3] + c[1];
      default: return c[3] - c[1];
    }
  };
  auto triangle = [&](uint32_t a, uint32_t b, uint32_t c) {
    std::array<float, 4> poly[10] = {clip_[a], clip_[b], clip_[c]}, next[10];
    int count = 3;
    for (int plane = 0; plane < 5 && count; ++plane) {
      int out = 0, kept = 0;
      for (int i = 0; i < count; ++i) kept += inside(poly[i], plane) >= 0.0f;
      if (kept == count) continue;  // nothing to cut
      for (int i = 0; i < count; ++i) {
        const std::array<float, 4>&from = poly[i], &to = poly[(i + 1) % count];
        const float df = inside(from, plane), dt = inside(to, plane);
        if (df >= 0.0f) next[out++] = from;
        if ((df >= 0.0f) != (dt >= 0.0f)) {
          const float t = df / (df - dt);
          for (int k = 0; k < 4; ++k) next[out][k] = from[k] + (to[k] - from[k]) * t;
          ++out;
        }
      }
      count = out;
      std::copy(next, next + count, poly);
    }
    for (int i = 0; i < count; ++i) add(poly[i]);
  };
  const uint32_t corners = d.index_count ? d.index_count : d.vertex_count;
  if (d.index_count && size_t(d.first_index) + d.index_count > frame.indices.size()) return whole;
  auto corner = [&](uint32_t i) { return d.index_count ? uint32_t(frame.indices[d.first_index + i]) : i; };
  if (d.index_count) {
    for (uint32_t i = 0; i < corners; ++i) {
      if (corner(i) >= d.vertex_count) return whole;  // (a strip's restart mark, or a bad index)
    }
  }
  if (d.topology == Topology::kTriangleList) {
    for (uint32_t i = 0; i + 2 < corners; i += 3) triangle(corner(i), corner(i + 1), corner(i + 2));
  } else {
    for (uint32_t i = 0; i + 2 < corners; ++i) triangle(corner(i), corner(i + 1), corner(i + 2));
  }
  Bounds b{Region{}, Region{}};
  if (hi_x < lo_x || hi_y < lo_y) return b;  // all of it is off the screen
  b.screen = Region{0.5f + 0.5f * lo_x, 0.5f - 0.5f * hi_y, 0.5f + 0.5f * hi_x, 0.5f - 0.5f * lo_y}.Clip(Region::All());
  // A sliver thinner than a float step still covers pixel centres' edges: a
  // pixel of margin on every side (the callers add their own on top).
  const float px = 1.0f / float(size.width), py = 1.0f / float(size.height);
  b.screen = Region{b.screen.x0 - px, b.screen.y0 - py, b.screen.x1 + px, b.screen.y1 + py}.Clip(Region::All());
  // The viewport: usually the whole surface.
  if (d.viewport.width > 0.0f && d.viewport.height > 0.0f) {
    const float sx = images.PixelsPerGameX() * px, sy = images.PixelsPerGameY() * py;
    const Viewport& v = d.viewport;
    b.surface = Region{(v.x + b.screen.x0 * v.width) * sx - px, (v.y + b.screen.y0 * v.height) * sy - py,
                       (v.x + b.screen.x1 * v.width) * sx + px, (v.y + b.screen.y1 * v.height) * sy + py}
                    .Clip(Region::All());
  } else {
    b.surface = b.screen;
  }
  return b;
}

// `covers`: a rectangle of two triangles over every pixel centre of the
// surface, whose material throws no pixel away. `identity`: besides, its
// texture (same size as the surface) is laid over it corner to corner and
// nothing changes its colours, so the surface becomes a copy of the texture.
void FramePlan::FullScreenQuad(const Frame& frame, const DrawCommand& d, const PlanImages::Size& size,
                               const PlanImages& images, bool& covers, bool& identity) const {
  covers = identity = false;
  if (d.mesh || d.index_count || d.vertex_count != 4 || d.topology != Topology::kTriangleStrip ||
      !d.layout.stride || !Opaque(d) || !size.width || !size.height) {
    return;
  }
  if (d.material != Material::kSimple && d.material != Material::kDof) return;
  // The viewport must be the whole surface.
  const Viewport& v = d.viewport;
  const float sx = images.PixelsPerGameX(), sy = images.PixelsPerGameY();
  if (v.width > 0.0f && v.height > 0.0f &&
      (v.x != 0.0f || v.y != 0.0f || std::fabs(v.width * sx - float(size.width)) > 0.01f ||
       std::fabs(v.height * sy - float(size.height)) > 0.01f)) {
    return;
  }
  const uint8_t* bytes = reinterpret_cast<const uint8_t*>(frame.vertex_data.data());
  const size_t byte_count = frame.vertex_data.size() * 4;
  float x[4], y[4], u[4] = {}, w[4] = {};
  bool white = true;
  for (uint32_t i = 0; i < 4; ++i) {
    const size_t at = size_t(d.vertex_offset) + size_t(i) * d.layout.stride;
    if (at + d.layout.stride > byte_count) return;
    float p[3], c[4];
    std::memcpy(p, bytes + at, 12);
    for (int r = 0; r < 4; ++r) c[r] = d.mvp[r] * p[0] + d.mvp[4 + r] * p[1] + d.mvp[8 + r] * p[2] + d.mvp[12 + r];
    if (!(c[3] > 1e-6f) || !(c[2] >= 0.0f) || !(c[2] <= c[3])) return;  // behind or cut by the depth range
    x[i] = 0.5f + 0.5f * c[0] / c[3];
    y[i] = 0.5f - 0.5f * c[1] / c[3];
    if (d.layout.uv != VertexLayout::kAbsent) {
      std::memcpy(&u[i], bytes + at + d.layout.uv, 4);
      std::memcpy(&w[i], bytes + at + d.layout.uv + 4, 4);
    }
    if (d.layout.colour != VertexLayout::kAbsent) {
      uint32_t colour;
      std::memcpy(&colour, bytes + at + d.layout.colour, 4);
      white &= colour == 0xFFFFFFFFu;
    }
  }
  // Every corner within a fiftieth of a pixel of the picture's corner, all
  // four corners different, the strip's shared edge (1-2) a diagonal.
  const float ex = 0.02f / float(size.width), ey = 0.02f / float(size.height);
  uint32_t seen = 0;
  for (int i = 0; i < 4; ++i) {
    const bool right = x[i] > 0.5f, low = y[i] > 0.5f;
    if (std::fabs(x[i] - (right ? 1.0f : 0.0f)) > ex || std::fabs(y[i] - (low ? 1.0f : 0.0f)) > ey) return;
    seen |= 1u << (right * 2 + low);
  }
  if (seen != 0xF || (x[1] > 0.5f) == (x[2] > 0.5f) || (y[1] > 0.5f) == (y[2] > 0.5f)) return;
  covers = true;
  if (d.material != Material::kSimple || !d.textured || d.palette.present() || d.fog || d.fade_rgb ||
      d.fade != 1.0f || d.tint[0] != 1.0f || d.tint[1] != 1.0f || d.tint[2] != 1.0f || !white ||
      d.block != DrawCommand::kNoBlock || d.layout.uv == VertexLayout::kAbsent) {
    return;
  }
  for (int i = 0; i < 4; ++i) {
    if (std::fabs(u[i] - x[i]) > 2 * ex || std::fabs(w[i] - y[i]) > 2 * ey) return;
  }
  identity = true;
}

// -----------------------------------------------------------------------------
// The plan
// -----------------------------------------------------------------------------

void FramePlan::Build(const Frame& frame, const std::vector<Draw>& draws, const PlanImages& images,
                      PlanLevel level) {
  ++frame_number_;
  ++stats_.frames;
  const size_t n = frame.commands.size();
  commands_.assign(n, CommandPlan{});
  order_.resize(n);
  for (size_t i = 0; i < n; ++i) order_[i] = uint32_t(i);
  using Type = Command::Type;
  using Do = CommandPlan::Do;
  const bool full = level >= PlanLevel::kFull;
  std::vector<PlanImages::CopyTarget> targets(n);

  // --- 1. Forwards: join the strips, find repeats, shares, whole clears,
  //        where the stencil can be anything but 0, and reads of a copy made
  //        in an earlier frame -------------------------------------------------
  // Per surface: bumped by whatever may write it (any draw that names it).
  std::unordered_map<uint32_t, uint32_t> generation;
  struct LastCopy {
    ResolveCommand r;
    uint32_t generation;
  };
  std::unordered_map<uint32_t, LastCopy> last_copy;           // by texture key + depth
  std::unordered_set<uint64_t> written;                       // CarryKeys written whole this frame
  std::unordered_map<uint32_t, Region> surface_stencil;       // depth surface -> where it isn't 0
  std::unordered_map<uint32_t, Region> copied_stencil;        // texture key -> the same, of its copy
  std::vector<Region> shadow_area(full ? frame.draws.size() : 0, Region::All());
  std::vector<float> shadow_reach(shadow_area.size(), 0.0f);
  std::vector<Bounds> bounds(full ? frame.draws.size() : 0, Bounds{Region::All(), Region::All()});
  auto stencil_of = [&](uint32_t depth) -> Region& {
    return surface_stencil.try_emplace(depth, Region::All()).first->second;  // unknown at the start
  };
  auto touch = [&](const Targets& t) {
    ++generation[t.colour];
    if (t.depth) ++generation[t.depth];
  };
  for (size_t ci = 0; ci < n && level != PlanLevel::kNone; ++ci) {
    const Command& c = frame.commands[ci];
    CommandPlan& p = commands_[ci];
    if (c.type == Type::kView) {
      ++generation[frame.views[c.index].surface];
      continue;
    }
    if (c.type == Type::kDraw) {
      const DrawCommand& d = frame.draws[c.index];
      const Draw& draw = draws[c.index];
      touch(d.targets);
      if (!draw.drawn) continue;
      for (const CopyRead& r : draw.reads) {
        if (r.kind == CopyRead::kNone || written.count(CarryKey(r.key, r.kind))) continue;
        Carry& carry = carry_[CarryKey(r.key, r.kind)];
        carry.read_frame = frame_number_;
        if (carry.cut) surprises_.push_back(r.key);
        carry.cut = false;
      }
      if (!full) continue;
      const PlanImages::Size size = images.SurfaceSize(d.targets.colour);
      const bool writes_stencil = WritesStencil(d);
      // The draws whose place on the screen matters: they read copies at
      // their own pixels, or they mark the stencil.
      if (writes_stencil || d.material == Material::kParticle || d.material == Material::kWater) {
        bounds[c.index] = BoundsOf(frame, d, size, images);
      }
      if (writes_stencil && d.material != Material::kShadow) {
        const bool same = images.SurfaceSize(d.targets.depth) == size;
        stencil_of(d.targets.depth).Add(same ? bounds[c.index].surface : Region::All());
      }
      if (d.material == Material::kShadow && d.block != DrawCommand::kNoBlock) {
        // shadow.frag: 1 - (the weights of the taps that find a non-zero
        // stencil), multiplied into the picture. No tap reaches further than
        // the largest offset, so further away than that from any marked
        // stencil it multiplies by exactly 1.
        const ShadowParams& s = frame.blocks[d.block].shadow;
        float reach = 0.0f;
        for (const auto& o : s.offsets) reach = std::max({reach, std::fabs(o[0]), std::fabs(o[1])});
        reach *= std::max(std::fabs(s.softness[0]), 1.0f);
        // Its texture coordinates must be the screen's (they are its
        // positions, shadow.vert), and its blend "picture x result".
        bool screen_uv = !d.mesh && !d.index_count && d.vertex_count == 4 && size.width && size.height;
        const uint8_t* bytes = reinterpret_cast<const uint8_t*>(frame.vertex_data.data());
        for (uint32_t v = 0; v < 4 && screen_uv; ++v) {
          const size_t at = size_t(d.vertex_offset) + size_t(v) * d.layout.stride;
          if (at + 12 > frame.vertex_data.size() * 4) {
            screen_uv = false;
            break;
          }
          float q[3], h[4];
          std::memcpy(q, bytes + at, 12);
          for (int r = 0; r < 4; ++r) h[r] = d.mvp[r] * q[0] + d.mvp[4 + r] * q[1] + d.mvp[8 + r] * q[2] + d.mvp[12 + r];
          screen_uv = h[3] > 1e-6f && std::fabs(0.5f + 0.5f * h[0] / h[3] - q[0]) < 1e-3f &&
                      std::fabs(0.5f - 0.5f * h[1] / h[3] - q[1]) < 1e-3f;
        }
        const bool multiplies = d.blend.enable && d.blend.op == 0 && d.blend.src == 8 && d.blend.dst == 0;
        auto it = copied_stencil.find(draw.reads[0].key);
        if (screen_uv && multiplies && std::isfinite(reach) && draw.reads[0].kind == CopyRead::kStencil &&
            draw.reads[0].clamped && it != copied_stencil.end()) {
          shadow_area[c.index] = it->second.Grown(reach + 3.0f / float(size.width), reach + 3.0f / float(size.height));
          shadow_reach[c.index] = reach;
        }
      }
      bool covers = false, identity = false;
      if (d.vertex_count == 4 && !d.mesh) FullScreenQuad(frame, d, size, images, covers, identity);
      p.overwrites = covers;
      if (identity && draw.reads[0].kind == CopyRead::kColour && size.samples == 1) {
        // The texture must be the surface's size (then they can share).
        for (size_t back = ci; back-- > 0;) {
          const Command& b = frame.commands[back];
          if (b.type != Type::kResolve || !targets[back].exists || targets[back].key != draw.reads[0].key ||
              frame.resolves[b.index].depth) {
            continue;
          }
          if (targets[back].size == size) p.action = Do::kShareToSurface;
          break;
        }
      }
      continue;
    }
    if (c.type == Type::kClear) {
      const ClearCommand& k = frame.clears[c.index];
      touch(k.targets);
      // The clears after this one that only go on with it (the strips).
      size_t last = ci;
      while (last + 1 < n && frame.commands[last + 1].type == Type::kClear) {
        const ClearCommand& o = frame.clears[frame.commands[last + 1].index];
        if (o.targets != k.targets || o.colour != k.colour || o.depth != k.depth || o.stencil != k.stencil ||
            std::memcmp(o.colour_value, k.colour_value, sizeof(k.colour_value)) != 0 ||
            o.depth_value != k.depth_value || o.stencil_value != k.stencil_value) {
          break;
        }
        ++last;
      }
      if (!full) continue;
      // Do their rectangles cover the surface? (All of one height; walk to
      // the right for as long as one starts where we are.)
      const PlanImages::Size size = images.SurfaceSize(k.targets.colour);
      const float sx = images.PixelsPerGameX(), sy = images.PixelsPerGameY();
      bool whole = false;
      float reached = 0.0f;
      for (bool grew = true; grew && !whole && size.width;) {
        grew = false;
        for (size_t i = ci; i <= last && !whole; ++i) {
          const ClearCommand& o = frame.clears[frame.commands[i].index];
          if (o.rects.empty()) whole = true;
          for (const auto& r : o.rects) {
            if (float(r[1]) * sy > 0.0f || float(r[3]) * sy < float(size.height) - 0.5f) continue;
            if (float(r[0]) * sx <= reached + 0.01f && float(r[2]) * sx > reached) {
              reached = float(r[2]) * sx;
              grew = true;
            }
          }
          whole |= reached >= float(size.width) - 0.5f;
        }
      }
      // The depth surface must be the same size to be cleared with it.
      if (k.targets.depth && !(images.SurfaceSize(k.targets.depth) == size)) whole = false;
      if (k.stencil && k.targets.depth) {
        if (k.stencil_value != 0) {
          stencil_of(k.targets.depth) = Region::All();
        } else if (whole) {
          stencil_of(k.targets.depth) = Region{};
        }
      }
      if (whole) {
        p.whole = true;
        for (size_t i = ci + 1; i <= last; ++i) {
          commands_[i].action = Do::kSkip;
          commands_[i].why = "joined";
        }
        ci = last;
      }
      continue;
    }
    // A copy: join the strips behind it.
    ResolveCommand m = frame.resolves[c.index];
    const size_t first = ci;
    while (ci + 1 < n && frame.commands[ci + 1].type == Type::kResolve) {
      const ResolveCommand& o = frame.resolves[frame.commands[ci + 1].index];
      const bool joins = o.source == m.source && o.depth == m.depth && o.dest.fetch == m.dest.fetch &&
                         o.sample_select == m.sample_select && !o.frontbuffer && !m.frontbuffer && o.y0 == m.y0 &&
                         o.y1 == m.y1 && o.dest_x - o.x0 == m.dest_x - m.x0 && o.dest_y - o.y0 == m.dest_y - m.y0 &&
                         o.x0 <= m.x1 && o.x1 >= m.x0;
      if (!joins) break;
      const int32_t shift = m.dest_x - m.x0;
      m.x0 = std::min(m.x0, o.x0);
      m.x1 = std::max(m.x1, o.x1);
      m.dest_x = m.x0 + shift;
      ++ci;
      commands_[ci].action = Do::kSkip;
      commands_[ci].why = "joined";
      ++stats_.joined;
    }
    p.resolve = m;
    const PlanImages::CopyTarget t = targets[first] = images.TargetOfCopy(m);
    if (!t.exists) continue;
    const uint32_t copy_id = t.key | (m.depth ? 1u : 0u);
    const PlanImages::Size source = images.SurfaceSize(m.source);
    const bool share = full && !m.depth && t.whole && t.from_whole && source.samples == 1;
    if (!share) {
      auto it = last_copy.find(copy_id);
      if (it != last_copy.end() && it->second.generation == generation[m.source] && SameSurfaceCopy(it->second.r, m)) {
        p.action = Do::kSkip;
        p.why = "repeat";
        ++stats_.repeated;
        continue;
      }
    } else {
      p.action = Do::kShareToTexture;
      ++stats_.shared;
    }
    last_copy[copy_id] = {m, generation[m.source]};
    if (t.whole) {
      if (m.depth) {
        written.insert(CarryKey(t.key, CopyRead::kDepth));
        written.insert(CarryKey(t.key, CopyRead::kStencil));
      } else {
        written.insert(CarryKey(t.key, CopyRead::kColour));
      }
    }
    if (m.depth && full) copied_stencil[t.key] = t.whole && t.from_whole ? stencil_of(m.source) : Region::All();
  }
  if (level == PlanLevel::kNone) {
    for (size_t ci = 0; ci < n; ++ci) {
      if (frame.commands[ci].type == Type::kResolve) commands_[ci].resolve = frame.resolves[frame.commands[ci].index];
    }
    return;
  }

  // --- 2. Backwards: what does somebody still need? ---------------------------
  // Surfaces: all of each at the frame's end (the next frame may draw on).
  std::unordered_map<uint32_t, Region> colour, depth, stencil;
  auto live = [](std::unordered_map<uint32_t, Region>& map, uint32_t key) -> Region& {
    return map.try_emplace(key, Region::All()).first->second;
  };
  // Copies: only the ones frames read before writing them.
  std::unordered_map<uint64_t, Region> copies;
  auto copy_live = [&](uint32_t key, CopyRead::Kind kind) -> Region& {
    const uint64_t k = CarryKey(key, kind);
    auto it = copies.find(k);
    if (it != copies.end()) return it->second;
    auto carry = carry_.find(k);
    const bool carried =
        carry != carry_.end() && carry->second.read_frame && carry->second.read_frame + kCarryFrames >= frame_number_;
    return copies.emplace(k, carried ? Region::All() : Region{}).first->second;
  };
  std::unordered_set<uint64_t> last_seen;  // CarryKeys whose last copy of the frame is behind us
  for (size_t ci = n; ci-- > 0;) {
    const Command& c = frame.commands[ci];
    CommandPlan& p = commands_[ci];
    if (p.action == Do::kSkip) continue;
    switch (c.type) {
      case Type::kView: {
        // Split screen copies whole surfaces to and fro.
        live(colour, frame.views[c.index].surface) = Region::All();
        break;
      }
      case Type::kClear: {
        if (!full) break;
        const ClearCommand& k = frame.clears[c.index];
        Region need;
        if (k.colour) need.Add(live(colour, k.targets.colour));
        if (k.targets.depth && k.depth) need.Add(live(depth, k.targets.depth));
        if (k.targets.depth && k.stencil) need.Add(live(stencil, k.targets.depth));
        if (need.empty()) {
          p.action = Do::kSkip;
          p.why = "nobody looks";
          break;
        }
        if (p.whole) {
          if (k.colour) live(colour, k.targets.colour) = Region{};
          if (k.targets.depth && k.depth) live(depth, k.targets.depth) = Region{};
          if (k.targets.depth && k.stencil) live(stencil, k.targets.depth) = Region{};
        }
        break;
      }
      case Type::kDraw: {
        const DrawCommand& d = frame.draws[c.index];
        const Draw& draw = draws[c.index];
        if (!draw.drawn) break;
        if (!full) {
          for (const CopyRead& r : draw.reads) {
            if (r.kind != CopyRead::kNone) copy_live(r.key, r.kind) = Region::All();
          }
          break;
        }
        const uint32_t s = d.targets.colour, z = d.targets.depth;
        const PlanImages::Size size = images.SurfaceSize(s);
        const bool same_depth = !z || images.SurfaceSize(z) == size;
        if (p.action == Do::kShareToSurface) {
          const Region need = live(colour, s);
          if (need.empty()) {
            p.action = Do::kSkip;
            p.why = "nobody looks";
            ++stats_.draws_skipped;
            break;
          }
          copy_live(draw.reads[0].key, CopyRead::kColour) = Region::All();
          live(colour, s) = Region{};
          break;
        }
        Region need;
        if (d.colour_mask & 0xF) need.Add(live(colour, s));
        const bool writes_stencil = WritesStencil(d);
        if (same_depth) {
          if (WritesDepth(d)) need.Add(live(depth, z));
          if (writes_stencil) need.Add(live(stencil, z));
        } else {
          need = Region::All();
        }
        const Bounds& at = bounds[c.index];
        Region region = need;
        if (d.material == Material::kShadow && !(writes_stencil && !live(stencil, z).empty()) && !WritesDepth(d)) {
          region = region.Clip(shadow_area[c.index]);
        }
        const Region touched = region.Clip(at.surface);
        if (touched.empty()) {
          p.action = Do::kSkip;
          p.why = need.empty() ? "nobody looks" : d.material == Material::kShadow ? "no shadow in sight" : "off screen";
          ++stats_.draws_skipped;
          break;
        }
        p.region = region;
        if (p.overwrites) live(colour, s) = Region{};
        // What it reads: its own surfaces' depth and stencil where it draws...
        if (z) {
          const Region pixels = same_depth ? touched : Region::All();
          if (d.depth_test) live(depth, z).Add(pixels);
          if (d.stencil.enable) live(stencil, z).Add(pixels);
        }
        // ... and the copies on its texture slots.
        const float px = size.width ? 1.0f / float(size.width) : 0.0f, py = size.height ? 1.0f / float(size.height) : 0.0f;
        const bool plain_view = d.viewport.width <= 0.0f ||
                                (d.viewport.x == 0.0f && d.viewport.y == 0.0f &&
                                 std::fabs(d.viewport.width * images.PixelsPerGameX() * px - 1.0f) < 1e-4f &&
                                 std::fabs(d.viewport.height * images.PixelsPerGameY() * py - 1.0f) < 1e-4f);
        for (size_t slot = 0; slot < draw.reads.size(); ++slot) {
          const CopyRead& r = draw.reads[slot];
          if (r.kind == CopyRead::kNone) continue;
          Region read = Region::All();
          // In screen coordinates: where it draws (and is needed).
          const Region screen = plain_view ? at.screen.Clip(region) : at.screen;
          float dx = -1.0f, dy = -1.0f;  // how far from its own pixel it looks (< 0: anywhere)
          const MaterialBlock* block = d.block != DrawCommand::kNoBlock ? &frame.blocks[d.block] : nullptr;
          if (d.material == Material::kParticle && r.kind == CopyRead::kDepth) {
            dx = 4.0f * px, dy = 4.0f * py;  // its own pixel (the low-res layer's pixels are up to 4 wide)
          } else if (d.material == Material::kWater && block) {
            // water.frag: the reflection at up to half the bumpiness away in
            // both directions, the scene and its depth a quarter up or down
            // (and one game pixel above that).
            const float bump = std::fabs(block->water.bumpiness_blend_pixel[0]);
            const float row = std::fabs(block->water.bumpiness_blend_pixel[3]);
            const bool reflection = slot == 7;
            // Water without a reflection, or one mixed in by a strength of
            // 0, doesn't look at it (water.frag step 2 and 6).
            if (reflection && (!(block->water.flags[0] & kWaterReflection) || block->water.reflect_colour[3] == 0.0f)) {
              continue;
            }
            dx = (reflection ? 0.5f * bump : 0.0f) + 3.0f * px;
            dy = (reflection ? 0.5f : 0.25f) * bump + row + 3.0f * py;
          } else if (d.material == Material::kShadow && r.kind == CopyRead::kStencil && shadow_reach[c.index] > 0.0f) {
            dx = shadow_reach[c.index] + 3.0f * px, dy = shadow_reach[c.index] + 3.0f * py;
          }
          if (dx >= 0.0f && std::isfinite(dx) && std::isfinite(dy)) {
            const Region grown{screen.x0 - dx, screen.y0 - dy, screen.x1 + dx, screen.y1 + dy};
            // A sampler that wraps would come back in on the other side.
            const bool inside = grown.x0 >= 0.0f && grown.y0 >= 0.0f && grown.x1 <= 1.0f && grown.y1 <= 1.0f;
            read = screen.empty() ? Region{} : inside || r.clamped ? grown.Clip(Region::All()) : Region::All();
          }
          copy_live(r.key, r.kind).Add(read);
        }
        break;
      }
      case Type::kResolve: {
        const ResolveCommand& m = p.resolve;
        const PlanImages::CopyTarget& t = targets[ci];
        if (!t.exists) break;  // (no image: Resolve does nothing)
        auto surface_all = [&]() {
          if (m.depth) {
            live(depth, m.source) = live(stencil, m.source) = Region::All();
          } else {
            live(colour, m.source) = Region::All();
          }
        };
        auto done = [&](CopyRead::Kind kind, bool cut) {
          const uint64_t k = CarryKey(t.key, kind);
          if (last_seen.insert(k).second) carry_[k].cut = cut;
        };
        if (p.action == Do::kShareToTexture) {
          surface_all();
          copy_live(t.key, CopyRead::kColour) = Region{};
          done(CopyRead::kColour, false);
          break;
        }
        const bool exact = full && t.whole && t.from_whole;  // regions carry over one to one
        Region a, b;  // needed of the picture (or depth), of the stencil
        if (m.depth) {
          a = copy_live(t.key, CopyRead::kDepth);
          b = copy_live(t.key, CopyRead::kStencil);
        } else {
          // (The mirror image may be needed whole by the NEXT frame.)
          a = m.frontbuffer || m.mirror != ResolveCommand::Mirror::kNone ? Region::All() : copy_live(t.key, CopyRead::kColour);
        }
        if (a.empty() && b.empty()) {
          p.action = Do::kSkip;
          p.why = "nobody looks";
          p.poison = true;
          ++stats_.unread;
        } else {
          if (!exact) {
            a = Region::All();
            if (m.depth) b = Region::All();
          }
          p.region = a;
          p.stencil_region = b;
          ++stats_.copies_run;
          Region both = a;
          both.Add(b);
          stats_.copies_partial += !both.all();
          stats_.copy_area += double(both.x1 - both.x0) * (both.y1 - both.y0);
          if (m.depth) {
            live(depth, m.source).Add(a);
            live(stencil, m.source).Add(b);
          } else {
            live(colour, m.source).Add(a);
          }
        }
        if (m.depth) {
          done(CopyRead::kDepth, !a.all());
          done(CopyRead::kStencil, !b.all());
        } else {
          done(CopyRead::kColour, !a.all());
        }
        if (t.whole) {
          if (m.depth) {
            copy_live(t.key, CopyRead::kDepth) = copy_live(t.key, CopyRead::kStencil) = Region{};
          } else {
            copy_live(t.key, CopyRead::kColour) = Region{};
          }
        }
        break;
      }
    }
  }
  if (full) MoveSkyBehind(frame, draws);
}

// BEHIND (frame_plan.h). Looks for: a depth buffer just cleared to 0 (the far
// end: this game's depth is reversed), then draws that test the depth but
// don't write it (the sky), then solid draws. Behind the solid draws, the sky
// belongs exactly where the depth is still 0; the renderer draws it AT depth 0
// (a viewport whose depth range is 0..0) with the game's own test "in front of
// or equal", which then only passes there. A solid draw replaces what's under
// it completely, so it never cared about the sky; per sample of an
// anti-aliased edge just the same.
// (Tried as well and measured: the solid world nearest mesh first. No gain at
// any of five spots, 2-4% worse at two: little of it is painted over, and the
// new order changes textures and states more often. docs/findings/73.)
void FramePlan::MoveSkyBehind(const Frame& frame, const std::vector<Draw>& draws) {
  using Type = Command::Type;
  using Do = CommandPlan::Do;
  const size_t n = frame.commands.size();
  auto tests_in_front = [](const DrawCommand& d) {
    return d.targets.depth && d.depth_test && d.depth_func == 6 && !d.stencil.enable;
  };
  auto sky = [&](size_t ci) {
    const DrawCommand& d = frame.draws[frame.commands[ci].index];
    if (d.material != Material::kSimple || !tests_in_front(d) || d.depth_write || commands_[ci].overwrites) return false;
    for (const CopyRead& r : draws[frame.commands[ci].index].reads) {
      if (r.kind != CopyRead::kNone) return false;
    }
    return true;
  };
  auto solid = [&](size_t ci) {
    const DrawCommand& d = frame.draws[frame.commands[ci].index];
    return tests_in_front(d) && d.depth_write && !d.blend.enable && (d.colour_mask & 0xF) == 0xF;
  };
  // Commands that do nothing don't end a run.
  auto idle = [&](size_t ci) {
    const Command& c = frame.commands[ci];
    return commands_[ci].action == Do::kSkip || (c.type == Type::kDraw && !draws[c.index].drawn);
  };
  std::unordered_set<uint32_t> fresh;  // depth surfaces holding nothing but 0
  for (size_t ci = 0; ci < n; ++ci) {
    const Command& c = frame.commands[ci];
    if (idle(ci)) continue;
    if (c.type == Type::kClear) {
      const ClearCommand& k = frame.clears[c.index];
      if (!k.depth || !k.targets.depth) continue;
      if (k.depth_value != 0.0f) {
        fresh.erase(k.targets.depth);
      } else if (commands_[ci].whole) {
        fresh.insert(k.targets.depth);
      }
      continue;
    }
    if (c.type != Type::kDraw) continue;
    const DrawCommand& d = frame.draws[c.index];
    if (!fresh.count(d.targets.depth) || !sky(ci)) {
      if (WritesDepth(d)) fresh.erase(d.targets.depth);
      continue;
    }
    // The sky's draws, then the solid ones behind them.
    size_t first_solid = ci;
    auto same_place = [&](size_t i) {
      const DrawCommand& o = frame.draws[frame.commands[i].index];
      return frame.commands[i].type == Type::kDraw && o.targets == d.targets;
    };
    while (first_solid < n && (idle(first_solid) || (same_place(first_solid) && sky(first_solid)))) ++first_solid;
    size_t end = first_solid, count = 0;
    for (size_t i = first_solid; i < n; ++i) {
      if (idle(i)) continue;
      if (!same_place(i) || !solid(i)) break;
      end = i + 1;
      ++count;
    }
    if (!count) continue;
    size_t at = ci;
    for (size_t i = first_solid; i < end; ++i) order_[at++] = uint32_t(i);
    for (size_t i = ci; i < first_solid; ++i) {
      order_[at++] = uint32_t(i);
      if (idle(i)) continue;
      commands_[i].behind = true;
      ++stats_.moved;
    }
    fresh.erase(d.targets.depth);
    ci = end - 1;
  }
}

}  // namespace native
