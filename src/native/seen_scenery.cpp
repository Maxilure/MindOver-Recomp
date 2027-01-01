// =============================================================================
// native/seen_scenery.cpp -- rays against the drawn scenery (seen_scenery.h)
// =============================================================================
#include "seen_scenery.h"

#include <algorithm>
#include <array>
#include <bit>
#include <chrono>
#include <cmath>
#include <cstring>
#include <unordered_map>
#include <vector>

#include <fmt/format.h>
#include <rex/cvar.h>
#include <rex/logging.h>

#include "../players/split_screen.h"
#include "guest.h"

REXCVAR_DECLARE(bool, debug_free_look_trace);  // players/free_look.cpp

namespace seen_scenery {
namespace {

using Clock = std::chrono::steady_clock;
constexpr uint32_t kMostTriangles = 60000;  // of one mesh: more = not level geometry, or a wrong count
constexpr uint32_t kMostKept = 3000000;     // all together (~36 bytes each)
constexpr int kLeaf = 6;                    // triangles in a box that isn't split further

struct Vec { float v[3]; };
struct Triangle { Vec a, b, c; };
struct Node {
  float low[3], high[3];
  uint32_t first = 0, count = 0;  // a leaf: its triangles
  uint32_t right = 0;             // else: the left child follows, this is the right one
};
// WHAT A THING IN THE WAY DOES, per view (0-3): opens a soft round hole about
// the player (shaders/see_through.glsl) while it really hides them.
struct Hiding {
  uint8_t hides[4] = {};  // which of the player's points, by what was drawn since the last Look (bits, kPoints)
  float since[4] = {};    // seconds it has hidden them (up to kHold), running down after
  bool on[4] = {};
  float open[4] = {};     // 0 = solid .. 1 = the hole fully open, moving at a steady pace
  void Step(int v, uint8_t all, float dt);
};
struct Mesh {
  float world[16] = {};  // the level's: as drawn; a prop's: the identity (its own space)
  bool bad = false;      // can't be read: not asked about again
  float low[3] = {1e30f, 1e30f, 1e30f}, high[3] = {-1e30f, -1e30f, -1e30f};
  std::vector<Triangle> triangles;
  std::vector<Node> nodes;  // made by the first ray that comes near
  Clock::time_point seen{};
  // Of its surface, how much lies flat along each of its own axes (FLOORS).
  float flat[3] = {};
};
std::unordered_map<uint64_t, Mesh> g_meshes;
size_t g_kept = 0;  // triangles in all of them
Clock::time_point g_wanted{};
bool g_on = false;
uint32_t g_calls = 0;

uint32_t Word(const uint8_t* p, uint8_t endian) {  // one vertex word, as the GPU's endian mode gives it
  uint32_t w;
  std::memcpy(&w, p, 4);
  switch (endian) {
    case 1: return (w & 0x00FF00FFu) << 8 | (w & 0xFF00FF00u) >> 8;
    case 2: return __builtin_bswap32(w);
    case 3: return w << 16 | w >> 16;
    default: return w;
  }
}

// The mesh's triangles, in world space.
bool Copy(const native::DrawCommand& d, Mesh& m) {
  const uint32_t stride = d.layout.stride;
  const uint8_t* vertices = native::guest::TranslateReadable(d.vertex_buffer.address, d.vertex_buffer.size);
  if (!vertices || stride < 12) return false;
  const uint32_t vertex_room = d.vertex_buffer.size / stride;
  const uint8_t* indices = nullptr;
  uint32_t count = d.vertex_count;
  if (d.index_count) {
    count = d.index_count;
    indices = native::guest::TranslateReadable(d.index_buffer.address, count * 2);
    if (!indices) return false;
  }
  if (count < 3 || count > kMostTriangles * 3) return false;
  auto index = [&](uint32_t i) { return indices ? uint32_t(indices[2 * i] << 8 | indices[2 * i + 1]) : i; };
  auto place = [&](uint32_t at, Vec& out) {
    if (at >= vertex_room) return false;
    float in[3];
    for (int i = 0; i < 3; ++i) {
      const uint32_t w = Word(vertices + size_t(at) * stride + 4 * size_t(i), d.vertex_buffer.endian);
      std::memcpy(&in[i], &w, 4);
    }
    for (int i = 0; i < 3; ++i) {
      out.v[i] = m.world[i] * in[0] + m.world[4 + i] * in[1] + m.world[8 + i] * in[2] + m.world[12 + i];
      if (!std::isfinite(out.v[i])) return false;
    }
    return true;
  };
  const bool strip = d.topology == native::Topology::kTriangleStrip;
  for (uint32_t i = 0; i + 2 < count; i += strip ? 1 : 3) {
    const uint32_t a = index(i), b = index(i + 1), c = index(i + 2);
    if (a == b || b == c || a == c) continue;  // (a strip's joints)
    Triangle t;
    if (!place(a, t.a) || !place(b, t.b) || !place(c, t.c)) continue;
    for (const Vec* p : {&t.a, &t.b, &t.c}) {
      for (int k = 0; k < 3; ++k) m.low[k] = std::min(m.low[k], p->v[k]), m.high[k] = std::max(m.high[k], p->v[k]);
    }
    m.triangles.push_back(t);
  }
  return !m.triangles.empty();
}

// The tree of boxes over triangles first..first+count (split at the middle one
// along the longest side).
void Build(Mesh& m, uint32_t first, uint32_t count) {
  const size_t at = m.nodes.size();
  Node n;
  std::fill_n(n.low, 3, 1e30f), std::fill_n(n.high, 3, -1e30f);
  for (uint32_t i = first; i < first + count; ++i) {
    for (const Vec* p : {&m.triangles[i].a, &m.triangles[i].b, &m.triangles[i].c}) {
      for (int k = 0; k < 3; ++k) n.low[k] = std::min(n.low[k], p->v[k]), n.high[k] = std::max(n.high[k], p->v[k]);
    }
  }
  if (count <= uint32_t(kLeaf)) {
    n.first = first, n.count = count;
    m.nodes.push_back(n);
    return;
  }
  m.nodes.push_back(n);
  int axis = 0;
  for (int k = 1; k < 3; ++k) {
    if (n.high[k] - n.low[k] > n.high[axis] - n.low[axis]) axis = k;
  }
  auto middle = [axis](const Triangle& t) { return t.a.v[axis] + t.b.v[axis] + t.c.v[axis]; };
  const uint32_t half = count / 2;
  std::nth_element(m.triangles.begin() + first, m.triangles.begin() + first + half, m.triangles.begin() + first + count,
                   [&](const Triangle& x, const Triangle& y) { return middle(x) < middle(y); });
  Build(m, first, half);
  m.nodes[at].right = uint32_t(m.nodes.size());
  Build(m, first + half, count - half);
}

struct Ray {
  float o[3], d[3], inv[3];  // the line o + t x d, t 0..1
};
bool Touches(const Ray& r, const float low[3], const float high[3], float most) {
  float t0 = 0, t1 = most;
  for (int k = 0; k < 3; ++k) {
    const float a = (low[k] - r.o[k]) * r.inv[k], b = (high[k] - r.o[k]) * r.inv[k];
    t0 = std::max(t0, std::min(a, b)), t1 = std::min(t1, std::max(a, b));
  }
  return t0 <= t1;
}
// Moeller-Trumbore, both sides (a wall seen from behind isn't drawn, but the
// camera would still be outside the level there).
void Cross(const Ray& r, const Triangle& t, float& most) {
  float e1[3], e2[3], p[3], s[3], q[3];
  for (int k = 0; k < 3; ++k) e1[k] = t.b.v[k] - t.a.v[k], e2[k] = t.c.v[k] - t.a.v[k], s[k] = r.o[k] - t.a.v[k];
  auto cross = [](const float a[3], const float b[3], float o[3]) {
    o[0] = a[1] * b[2] - a[2] * b[1], o[1] = a[2] * b[0] - a[0] * b[2], o[2] = a[0] * b[1] - a[1] * b[0];
  };
  auto dot = [](const float a[3], const float b[3]) { return a[0] * b[0] + a[1] * b[1] + a[2] * b[2]; };
  cross(r.d, e2, p);
  const float det = dot(e1, p);
  if (std::fabs(det) < 1e-9f) return;
  const float u = dot(s, p) / det;
  if (u < 0 || u > 1) return;
  cross(s, e1, q);
  const float v = dot(r.d, q) / det;
  if (v < 0 || u + v > 1) return;
  const float hit = dot(e2, q) / det;
  if (hit > 0 && hit < most) most = hit;
}
}  // namespace

void Want(const float at[3]) {
  const auto now = Clock::now();
  g_wanted = now, g_on = true;
  if (++g_calls % 600) return;
  // Now and then: what hasn't been drawn for a while and is far away goes (an
  // area the game has unloaded; its memory may hold something else by now).
  for (auto it = g_meshes.begin(); it != g_meshes.end();) {
    const Mesh& m = it->second;
    float away = 0;
    for (int k = 0; k < 3; ++k) away = std::max({away, m.low[k] - at[k], at[k] - m.high[k]});
    if (now - m.seen > std::chrono::seconds(20) && (away > 60.0f || m.bad)) {
      g_kept -= m.triangles.size();
      it = g_meshes.erase(it);
    } else {
      ++it;
    }
  }
  REXLOG_DEBUG("Seen scenery: {} meshes, {} triangles", g_meshes.size(), g_kept);
}

namespace {
// --- PROPS (seen_scenery.h) -------------------------------------------------------
// One prop standing somewhere: all its pieces share its matrix, so its place.
struct Prop {
  float at[3] = {};
  float middle[3] = {}, reach = 0;  // its biggest piece: where its middle is, and half its diagonal
  std::vector<std::pair<uint64_t, std::array<float, 16>>> pieces;  // mesh (g_props), matrix
  Hiding hiding;
  uint32_t seen = 0;              // g_looks when last drawn
  // A PLATFORM (Platform() below): it has moved or tilted / hangs in the air.
  bool moved = false, hangs = false;
  uint32_t checked = 0;           // g_looks when `hangs` was last looked at (0 = never)
};
constexpr int kPoints = 4;  // head, chest, hips, knees
struct Watch {
  float eye[3] = {}, ends[kPoints][3] = {};
  float forward[3] = {}, up[3] = {}, point[3] = {};
  float size = 1;
  // How far along the lines to the player something counts (0..1): what they
  // hold or stand against, half a unit before them, doesn't.
  float until = 1;
  bool active = false;  // false = on the way back to the original camera: everything closes
  uint32_t look = 0;  // g_looks when set (0 = never)
};
std::unordered_map<uint64_t, Mesh> g_shapes;  // the props' meshes, each in its own space
struct Leaves {
  Mesh mesh;
  Hiding hiding;
};
std::unordered_map<uint64_t, Leaves> g_leaves;  // the level's cut-out / see-through sheets (LEAVES, below)
std::vector<Prop> g_props;
Watch g_watch[4];
uint32_t g_looks = 1;  // counts Look calls: old ones are found by it
int g_same[4] = {0, 1, 2, 3};  // LookAs
int g_only = -1;       // the last Look's view: whose the one picture is
// THE SKY is a thing put at the camera too (250 units across in every level
// looked at; the biggest real prop there is 21): everything would be "in" it.
constexpr float kBiggestProp = 40.0f, kSmallPiece = 8.0f;
constexpr float kLeast = 0.15f;    // in the middle of the hole this much still shows
// GRADUALLY: hidden this long before it opens, free this long before it
// closes (something only passing by does nothing), then this long to open / close.
constexpr float kWait = 0.10f, kHold = 0.30f, kOpenTime = 0.35f, kCloseTime = 0.45f;
// The hole: solid again this far from the player's middle (units, Crash).
constexpr float kHoleSize = 2.1f;
// PICKUPS and other small things hide nobody: half their diagonal under this.
constexpr float kTooSmall = 0.9f;
// FLOORS (dig spots, mounds, slabs, platforms, patches of ground: playtest,
// 2027-01-01): more than this share of the surface lies level (a crate's top and
// bottom: a third). They never open, and like the ground they stop the camera.
constexpr float kFloor = 0.5f;
// PLATFORMS ARE NO GROUND (playtest, 2027-01-01: moving platforms, balancers,
// platform puzzles: treat them like a prop). A floor that is a thing of its own
// opens like a crate and never pushes the camera. Two signs, either is enough:
//   * it MOVES: its matrix has changed by this much (units; of a turned axis)
//     since it was last drawn. Lifts, rafts, rolling logs, tilting slabs, and
//     for good: a raft waiting at its stop is still a raft;
//   * it HANGS: nothing of the level within this far below it (an iceberg
//     nobody has stepped on yet). Dig spots, mounds and patches of ground lie on
//     something. Only up to this size: a whole piece of ground over a chasm is
//     ground. Looked at again every so many Look calls (what is below may be
//     drawn later than the prop).
constexpr float kMovedBy = 0.03f, kTurnedBy = 0.006f, kAirBelow = 1.5f, kBiggestHanging = 9.0f;
constexpr uint32_t kCheckAgain = 45;
constexpr uint32_t kRemembered = 4000;  // Look calls an unseen prop is kept for (behind the camera)

// The level's own mesh: drawn where it was made, turned in no way (some levels'
// scenery is only moved up or down as a whole).
bool OfTheLevel(const float w[16]) {
  for (int i = 0; i < 16; ++i) {
    if (i != 13 && std::fabs(w[i] - (i % 5 ? 0.0f : 1.0f)) > (i < 12 ? 0.004f : 0.1f)) return false;
  }
  return true;
}
// A world point in a prop's own space (`w`: its matrix, column-major).
bool Inside(const float w[16], const float p[3], float out[3]) {
  const float a = w[0], b = w[4], c = w[8], d = w[1], e = w[5], f = w[9], g = w[2], h = w[6], i = w[10];
  const float det = a * (e * i - f * h) - b * (d * i - f * g) + c * (d * h - e * g);
  if (std::fabs(det) < 1e-9f) return false;
  const float x = p[0] - w[12], y = p[1] - w[13], z = p[2] - w[14], k = 1.0f / det;
  out[0] = k * ((e * i - f * h) * x + (c * h - b * i) * y + (b * f - c * e) * z);
  out[1] = k * ((f * g - d * i) * x + (a * i - c * g) * y + (c * d - a * f) * z);
  out[2] = k * ((d * h - e * g) * x + (b * g - a * h) * y + (a * e - b * d) * z);
  return true;
}
// The first surface on the line o + t x d (t 0..1) in one mesh, else `most`.
float HitMesh(Mesh& m, const Ray& r, float most) {
  if (m.bad || m.triangles.empty() || !Touches(r, m.low, m.high, most)) return most;
  if (m.nodes.empty()) Build(m, 0, uint32_t(m.triangles.size()));
  uint32_t stack[64];
  int depth = 0;
  stack[depth++] = 0;
  while (depth) {
    const uint32_t at = stack[--depth];
    const Node& n = m.nodes[at];
    if (!Touches(r, n.low, n.high, most)) continue;
    if (n.count) {
      for (uint32_t i = n.first; i < n.first + n.count; ++i) Cross(r, m.triangles[i], most);
    } else if (depth < 62) {
      stack[depth++] = at + 1;
      stack[depth++] = n.right;
    }
  }
  return most;
}
Ray RayOf(const float from[3], const float to[3]) {
  Ray r;
  for (int k = 0; k < 3; ++k) {
    r.o[k] = from[k], r.d[k] = to[k] - from[k];
    r.inv[k] = 1.0f / (std::fabs(r.d[k]) < 1e-9f ? 1e-9f : r.d[k]);
  }
  return r;
}

// `all`: the points everything in the way hides together, 0 = not active. A save
// totem hides the legs and the disc floating over it the head: neither alone is
// much, together the player is gone. One point alone (the knees) is nothing.
void Hiding::Step(int v, uint8_t all, float dt) {
  const bool now = hides[v] && std::popcount(all) >= 2;
  hides[v] = 0;
  since[v] = std::clamp(since[v] + (now ? dt : -dt), 0.0f, kHold);
  if (since[v] >= kWait && now) on[v] = true;
  if (since[v] <= 0.0f) on[v] = false;
  const float was = open[v];
  open[v] = std::clamp(open[v] + (on[v] ? dt / kOpenTime : -dt / kCloseTime), 0.0f, 1.0f);
  if (was != open[v] && REXCVAR_GET(debug_free_look_trace)) REXLOG_INFO("Seen scenery: hole {} in view {}: {:.2f} > {:.2f}", fmt::ptr(this), v + 1, was, open[v]);
}

// The view being drawn, if its player has the free camera; else -1.
int ViewNow() {
  const int drawing = split_screen::DrawingPlayer();
  const int v = drawing >= 0 && drawing < 4 ? g_same[drawing] : g_only;
  return g_on && v >= 0 && v < 4 && g_watch[v].look ? v : -1;
}

// The hole into the draw, as far open as it is now (frame.h see_through / hole).
// `world`: the mesh's matrix, d.mvp takes it from its own space to the picture.
void OpenHole(native::DrawCommand& d, const float world[16], const Hiding& hiding, int v) {
  const float open = hiding.open[v];
  if (open <= 0.0f) return;
  const Watch& w = g_watch[v];
  float middle[3], edge[3], clip[2][4];
  for (int k = 0; k < 3; ++k) {
    middle[k] = w.point[k] - (k == 1 ? 0.25f * w.size : 0.0f);
    edge[k] = middle[k] + w.up[k] * kHoleSize * w.size;
  }
  const float* const points[2] = {middle, edge};
  for (int n = 0; n < 2; ++n) {
    float in[3];
    if (!Inside(world, points[n], in)) return;
    for (int i = 0; i < 4; ++i) clip[n][i] = d.mvp[i] * in[0] + d.mvp[4 + i] * in[1] + d.mvp[8 + i] * in[2] + d.mvp[12 + i];
    if (!(clip[n][3] > 0.2f)) return;
  }
  const float x = clip[0][0] / clip[0][3], y = clip[0][1] / clip[0][3];
  const float smooth = open * open * (3.0f - 2.0f * open);
  const float radius = std::hypot((clip[1][0] / clip[1][3] - x) * 16.0f / 9.0f, clip[1][1] / clip[1][3] - y) * (0.35f + 0.65f * smooth);
  auto part = [](float value, float most) { return uint32_t(std::clamp(value, 0.0f, 1.0f) * most + 0.5f); };
  d.see_through = part(1.0f + (kLeast - 1.0f) * smooth, 1023) | std::max(1u, part(radius / 8.0f, 4095)) << 10;
  d.hole = part(x * 0.25f + 0.5f, 2047) | part(y * 0.25f + 0.5f, 2047) << 11 | part(clip[0][3] / 51.2f, 1023) << 22;
}

// The mesh in its own space (made once).
Mesh& ShapeOf(const native::DrawCommand& d, uint64_t key, Clock::time_point now) {
  const auto [it, fresh] = g_shapes.try_emplace(key);
  Mesh& m = it->second;
  m.seen = now;
  if (fresh) {
    for (int i = 0; i < 16; ++i) m.world[i] = i % 5 ? 0.0f : 1.0f;
    m.bad = !Copy(d, m);
    for (int k = 0; k < 3; ++k) m.bad = m.bad || m.high[k] - m.low[k] > kBiggestProp;
    float all = 0;
    for (const Triangle& t : m.triangles) {
      float a[3], b[3], n[3];
      for (int k = 0; k < 3; ++k) a[k] = t.b.v[k] - t.a.v[k], b[k] = t.c.v[k] - t.a.v[k];
      for (int k = 0; k < 3; ++k) n[k] = a[(k + 1) % 3] * b[(k + 2) % 3] - a[(k + 2) % 3] * b[(k + 1) % 3];
      const float area = std::sqrt(n[0] * n[0] + n[1] * n[1] + n[2] * n[2]);
      all += area;
      for (int k = 0; k < 3; ++k) m.flat[k] += std::fabs(n[k]) > 0.7f * area ? area : 0.0f;
    }
    for (float& f : m.flat) f /= std::max(all, 1e-9f);
  }
  return m;
}
// Is it a floor the way it stands now (FLOORS above)?
bool IsFloor(const Mesh& m, const float world[16]) {
  int up = 1;
  for (int k = 0; k < 3; ++k) {
    if (std::fabs(world[4 * k + 1]) > std::fabs(world[4 * up + 1])) up = k;
  }
  return m.flat[up] > kFloor;
}

// A floor of the kind that is ground: it never opens and stops the camera.
bool IsGround(const Prop& p, const Mesh& m, const float world[16]) { return !p.moved && !p.hangs && IsFloor(m, world); }

// Does this floor hang in the air (PLATFORMS ARE NO GROUND)? A line from its
// middle down to a little below its lowest point meets nothing of the level.
bool Hangs(const Prop& p, const Mesh& m, const float world[16]) {
  if (p.reach > kBiggestHanging) return false;
  float half = 0;  // its height, half
  for (int j = 0; j < 3; ++j) half += std::fabs(world[4 * j + 1]) * 0.5f * (m.high[j] - m.low[j]);
  const float from[3] = {p.middle[0], p.middle[1] + half, p.middle[2]};
  const float to[3] = {p.middle[0], p.middle[1] - half - kAirBelow, p.middle[2]};
  const Ray r = RayOf(from, to);
  for (auto& [key, level] : g_meshes) {
    if (HitMesh(level, r, 1.0f) < 1.0f) return false;
  }
  return true;
}

// `place`: where the prop is (its matrix's place; a small piece of the level: its middle).
void NoteProp(native::DrawCommand& d, Mesh& m, const float world[16], const float place[3], uint64_t key) {
  if (m.bad) return;
  // Which prop: the one whose place this is (it may have moved a little since).
  Prop* prop = nullptr;
  float best = 1.0f;
  for (Prop& q : g_props) {
    const float off = std::max({std::fabs(q.at[0] - place[0]), std::fabs(q.at[1] - place[1]), std::fabs(q.at[2] - place[2])});
    if (off < best) best = off, prop = &q;
  }
  if (!prop) prop = &g_props.emplace_back();
  for (int k = 0; k < 3; ++k) prop->at[k] = place[k];
  prop->seen = g_looks;
  float size = 0;
  for (int k = 0; k < 3; ++k) size += (m.high[k] - m.low[k]) * (m.high[k] - m.low[k]);
  size = 0.5f * std::sqrt(size) * std::sqrt(world[0] * world[0] + world[1] * world[1] + world[2] * world[2]);
  if (size >= 0.99f * prop->reach) {
    prop->reach = size;
    for (int k = 0; k < 3; ++k) {
      prop->middle[k] = world[12 + k];
      for (int j = 0; j < 3; ++j) prop->middle[k] += world[4 * j + k] * 0.5f * (m.low[j] + m.high[j]);
    }
  }
  std::array<float, 16> matrix;
  std::copy_n(world, 16, matrix.begin());
  const auto piece = std::find_if(prop->pieces.begin(), prop->pieces.end(), [&](const auto& p) { return p.first == key; });
  if (piece != prop->pieces.end()) {
    for (int i = 0; i < 15 && !prop->moved; ++i) {
      prop->moved = i % 4 != 3 && std::fabs(piece->second[size_t(i)] - matrix[size_t(i)]) > (i < 12 ? kTurnedBy : kMovedBy);
    }
    if (!prop->moved) matrix = piece->second;  // (creeping: measured from where it stood, not from the last frame)
    piece->second = matrix;
  }
  else if (prop->pieces.size() < 24) prop->pieces.emplace_back(key, matrix);

  const int v = ViewNow();
  if (v < 0 || prop->reach < kTooSmall) return;
  if (IsFloor(m, world)) {
    if (!prop->moved && (!prop->checked || g_looks - prop->checked > kCheckAgain)) {
      const bool was = prop->hangs;
      prop->checked = g_looks, prop->hangs = Hangs(*prop, m, world);
      if (was != prop->hangs && REXCVAR_GET(debug_free_look_trace)) {
        REXLOG_INFO("Seen scenery: floor at {:.1f} {:.1f} {:.1f} (half diagonal {:.1f}) {}", prop->middle[0], prop->middle[1],
                    prop->middle[2], prop->reach, prop->hangs ? "hangs in the air: a platform" : "lies on the level: ground");
      }
    }
    if (IsGround(*prop, m, world)) return;
  }
  const Watch& w = g_watch[v];
  float own = 0;
  for (int k = 0; k < 3; ++k) own += (prop->middle[k] - w.point[k]) * (prop->middle[k] - w.point[k]);
  if (std::sqrt(own) < w.size) return;  // (what the player holds or wears)
  float eye[3], end[3];
  if (w.active && Inside(world, w.eye, eye)) {
    for (int i = 0; i < kPoints; ++i) {
      if (prop->hiding.hides[v] & (1 << i)) continue;  // (another piece of it does already)
      if (Inside(world, w.ends[i], end) && HitMesh(m, RayOf(eye, end), w.until) < w.until) prop->hiding.hides[v] |= uint8_t(1 << i);
    }
  }
  if (REXCVAR_GET(debug_free_look_trace)) {  // (trace: each prop, once a second)
    static std::unordered_map<uint64_t, Clock::time_point> told;
    if (auto& t = told[key]; prop->hiding.hides[v] && Clock::now() - t > std::chrono::seconds(1)) {
      t = Clock::now();
      REXLOG_INFO("Seen scenery: prop at {:.1f} {:.1f} {:.1f} (half diagonal {:.1f}, material {}) hides points {:X}, open {:.2f}",
                  place[0], place[1], place[2], prop->reach, int(d.material), prop->hiding.hides[v], prop->hiding.open[v]);
    }
  }
  OpenHole(d, world, prop->hiding, v);
}
}  // namespace

void Forget() {
  g_meshes.clear(), g_shapes.clear(), g_leaves.clear(), g_props.clear();
  g_kept = 0;
}

void Look(int v, const float eye[3], const float forward[3], const float up[3], const float point[3], float size, bool active, float dt) {
  if (v < 0 || v > 3) return;
  ++g_looks;
  g_only = v, g_same[v] = v;
  Watch& w = g_watch[v];
  w.look = g_looks;
  float away[3], length = 0;
  for (int k = 0; k < 3; ++k) away[k] = eye[k] - point[k], length += away[k] * away[k];
  length = std::max(std::sqrt(length), 1e-3f);
  constexpr float kHeights[kPoints] = {0.55f, 0.0f, -0.5f, -1.0f};
  for (int k = 0; k < 3; ++k) w.eye[k] = eye[k], w.forward[k] = forward[k], w.up[k] = up[k], w.point[k] = point[k];
  w.size = size, w.active = active;
  w.until = std::max(0.3f, 1.0f - 0.5f * size / length);
  for (int i = 0; i < kPoints; ++i) {
    for (int k = 0; k < 3; ++k) w.ends[i][k] = point[k];
    w.ends[i][1] += size * kHeights[i];
  }
  uint8_t all = 0;
  for (const Prop& p : g_props) all |= p.hiding.hides[v];
  for (const auto& [key, leaves] : g_leaves) all |= leaves.hiding.hides[v];
  if (!active) all = 0;
  for (size_t i = 0; i < g_props.size();) {
    Prop& p = g_props[i];
    if (g_looks - p.seen > kRemembered) {
      p = std::move(g_props.back());
      g_props.pop_back();
      continue;
    }
    p.hiding.Step(v, all, dt);
    ++i;
  }
  for (auto& [key, leaves] : g_leaves) leaves.hiding.Step(v, all, dt);
}

void Stop(int v) {
  if (v < 0 || v > 3 || !g_watch[v].look) return;
  g_watch[v].look = 0;
  for (Prop& p : g_props) p.hiding.hides[v] = 0, p.hiding.since[v] = p.hiding.open[v] = 0, p.hiding.on[v] = false;
  for (auto& [key, l] : g_leaves) l.hiding.hides[v] = 0, l.hiding.since[v] = l.hiding.open[v] = 0, l.hiding.on[v] = false;
}

void NoteSkinned(native::DrawCommand& d, const float* vertices, uint32_t words, uint32_t count, const uint16_t* indices,
                 uint32_t index_count, const float world[16]) {
  const int v = ViewNow();
  if (v < 0 || count < 3 || index_count < 3) return;
  const Watch& w = g_watch[v];
  // In world space (a few hundred points, every frame anew: it is animated).
  static std::vector<Vec> at;
  at.resize(count);
  float low[3] = {1e30f, 1e30f, 1e30f}, high[3] = {-1e30f, -1e30f, -1e30f};
  for (uint32_t i = 0; i < count; ++i) {
    const float* p = vertices + size_t(i) * words;
    for (int k = 0; k < 3; ++k) {
      at[i].v[k] = world[k] * p[0] + world[4 + k] * p[1] + world[8 + k] * p[2] + world[12 + k];
      if (!std::isfinite(at[i].v[k])) return;
      low[k] = std::min(low[k], at[i].v[k]), high[k] = std::max(high[k], at[i].v[k]);
    }
  }
  float middle[3], reach = 0, own = 0;
  for (int k = 0; k < 3; ++k) {
    middle[k] = 0.5f * (low[k] + high[k]), reach += 0.25f * (high[k] - low[k]) * (high[k] - low[k]);
    own += (middle[k] - w.point[k]) * (middle[k] - w.point[k]);
  }
  reach = std::sqrt(reach);
  // Not the player themself, nor something they wear; not a whole piece of level.
  if (std::sqrt(own) < 1.3f * w.size || reach > 0.5f * kBiggestProp) return;
  Prop* prop = nullptr;
  // (An animated thing's middle sways; and its parts are drawn one by one: a save
  // totem's mouth belongs to the totem. Its biggest part says where it is.)
  float best = 1e30f;
  for (Prop& q : g_props) {
    if (!q.pieces.empty()) continue;
    const float off = std::max({std::fabs(q.at[0] - middle[0]), std::fabs(q.at[1] - middle[1]), std::fabs(q.at[2] - middle[2])});
    if (off < best && off < std::max({1.5f, q.reach, reach})) best = off, prop = &q;
  }
  if (!prop) prop = &g_props.emplace_back();
  if (reach >= 0.9f * prop->reach) {
    for (int k = 0; k < 3; ++k) prop->at[k] = prop->middle[k] = middle[k];
    prop->reach = reach;
  }
  prop->seen = g_looks;
  if (prop->reach < kTooSmall) return;
  for (int i = 0; i < kPoints && w.active; ++i) {
    const Ray r = RayOf(w.eye, w.ends[i]);
    float most = w.until;
    if (!Touches(r, low, high, most)) continue;
    for (uint32_t t = 0; t + 2 < index_count && most >= w.until; t += 3) {
      const uint32_t a = indices[t], b = indices[t + 1], c = indices[t + 2];
      if (a < count && b < count && c < count) Cross(r, Triangle{at[a], at[b], at[c]}, most);
    }
    if (most < w.until) prop->hiding.hides[v] |= uint8_t(1 << i);
  }
  OpenHole(d, world, prop->hiding, v);
}

float GlowShare(const float at[3]) {
  const int v = ViewNow();
  if (v < 0) return 1.0f;
  const Watch& w = g_watch[v];
  // The view's sideways axis; its sign isn't assumed (as split_screen.cpp NearHiddenFlightInView).
  const float side[3] = {w.up[1] * w.forward[2] - w.up[2] * w.forward[1], w.up[2] * w.forward[0] - w.up[0] * w.forward[2],
                         w.up[0] * w.forward[1] - w.up[1] * w.forward[0]};
  float share = 1.0f;
  for (const Prop& p : g_props) {
    const float left = 1.0f - 0.8f * p.hiding.open[v];
    if (left >= share) continue;
    float d[3];
    for (int k = 0; k < 3; ++k) d[k] = p.middle[k] - w.eye[k];
    const float x = d[0] * side[0] + d[1] * side[1] + d[2] * side[2], y = d[0] * w.up[0] + d[1] * w.up[1] + d[2] * w.up[2],
                z = d[0] * w.forward[0] + d[1] * w.forward[1] + d[2] * w.forward[2];
    const float off = std::hypot(std::min(std::fabs(at[0] - x), std::fabs(at[0] + x)), at[1] - y, at[2] - z);
    if (off < p.reach + 2.0f) share = left;
  }
  return share;
}
bool AnySeeThrough() {
  if (!g_on) return false;
  for (const Prop& p : g_props) {
    for (const float open : p.hiding.open) {
      if (open > 0.0f) return true;
    }
  }
  return false;
}

void LookAs(int view, int host) {
  if (view >= 0 && view < 4 && host >= 0 && host < 4) g_same[view] = host;
}

bool OnProp(const float at[3]) {
  constexpr float kRound = 0.35f;
  for (const Prop& p : g_props) {
    for (const auto& [key, world] : p.pieces) {
      const auto it = g_shapes.find(key);
      float in[3];
      if (it == g_shapes.end() || it->second.bad || IsGround(p, it->second, world.data()) || !Inside(world.data(), at, in)) continue;
      const Mesh& m = it->second;
      bool inside = true;
      for (int k = 0; k < 3 && inside; ++k) inside = in[k] > m.low[k] - kRound && in[k] < m.high[k] + kRound;
      if (inside) return true;
    }
  }
  return false;
}

namespace {
// LEAVES: bushes and treetops are big cut-out sheets of the level, one mesh for
// many of them. One in the way gets a HOLE round the player instead of being
// see-through all over (shaders/see_through.glsl): `hole` = where the player is
// on the picture and how far away, packed for the shader.
void NoteLeaves(native::DrawCommand& d, const float world[16], uint64_t key, Clock::time_point now) {
  const int v = ViewNow();
  if (v < 0) return;
  const auto [it, fresh] = g_leaves.try_emplace(key);
  Mesh& m = it->second.mesh;
  Hiding& hiding = it->second.hiding;
  m.seen = now;
  if (fresh) {
    for (int i = 0; i < 16; ++i) m.world[i] = i % 5 ? 0.0f : 1.0f;
    m.bad = !Copy(d, m);
  }
  if (m.bad) return;
  const Watch& w = g_watch[v];
  float eye[3], end[3];
  if (w.active && Inside(world, w.eye, eye)) {
    for (int i = 0; i < kPoints; ++i) {
      if (Inside(world, w.ends[i], end) && HitMesh(m, RayOf(eye, end), w.until) < w.until) hiding.hides[v] |= uint8_t(1 << i);
    }
  }
  OpenHole(d, world, hiding, v);
}
}  // namespace

void Note(native::DrawCommand& d, const float world[16]) {
  if (!g_on) return;
  const auto now = Clock::now();
  if (now - g_wanted > std::chrono::seconds(5)) {  // nobody asks any more
    g_on = false;
    Forget();
    return;
  }
  // Solid things only: filled in, hiding what is behind them.
  if (d.material != native::Material::kSimple && d.material != native::Material::kLitSimple &&
      d.material != native::Material::kReflect) {
    return;
  }
  if (!d.depth_test || !d.depth_write) return;
  const bool leaves = d.blend.enable ? d.blend.dst != 1 : d.alpha_test;  // (not glows)
  if (d.blend.enable && !leaves) return;
  if (d.topology != native::Topology::kTriangleList && d.topology != native::Topology::kTriangleStrip) return;
  const uint64_t key = (uint64_t(d.vertex_buffer.address) << 32 | d.index_buffer.address) ^
                       uint64_t(d.index_count ? d.index_count : d.vertex_count) * 0x9E3779B97F4A7C15ull;
  if (!OfTheLevel(world)) {
    // (Blended: painted on or glass, like the circle of a dig spot: left alone.)
    if (!d.blend.enable) NoteProp(d, ShapeOf(d, key, now), world, world + 12, key);
    return;
  }
  // A SMALL PIECE of its own in the level's geometry (a bush, a fence, a fish
  // bone) is a prop to whoever plays, whatever the files call it.
  if (Mesh& m = ShapeOf(d, key, now); !m.bad && !m.triangles.empty()) {
    float size = 0, middle[3];
    for (int k = 0; k < 3; ++k) {
      size = std::max(size, m.high[k] - m.low[k]), middle[k] = world[12 + k] + 0.5f * (m.low[k] + m.high[k]);
    }
    if (size < kSmallPiece && !d.blend.enable && !IsFloor(m, world)) return NoteProp(d, m, world, middle, key);
  }
  if (leaves) {
    if (d.material == native::Material::kSimple) NoteLeaves(d, world, key, now);
    return;
  }
  const auto [it, fresh] = g_meshes.try_emplace(key);
  Mesh& m = it->second;
  m.seen = now;
  if (!fresh) return;
  std::memcpy(m.world, world, sizeof(m.world));
  if (g_kept > kMostKept || !Copy(d, m)) {
    m.bad = true;
    m.triangles.clear();
    return;
  }
  g_kept += m.triangles.size();
  return;
}

float Hit(const float from[3], const float to[3]) {
  const Ray r = RayOf(from, to);
  float most = 1.0f;
  for (auto& [key, m] : g_meshes) most = HitMesh(m, r, most);
  // The props that are floors (FLOORS), where they stand now.
  for (const Prop& p : g_props) {
    for (const auto& [key, world] : p.pieces) {
      const auto it = g_shapes.find(key);
      float a[3], b[3];
      if (it == g_shapes.end() || it->second.bad || !IsGround(p, it->second, world.data()) || p.reach < kTooSmall) continue;
      if (Inside(world.data(), from, a) && Inside(world.data(), to, b)) most = HitMesh(it->second, RayOf(a, b), most);
    }
  }
  return most < 1.0f ? most * std::sqrt(r.d[0] * r.d[0] + r.d[1] * r.d[1] + r.d[2] * r.d[2]) : 1e30f;
}

}  // namespace seen_scenery
