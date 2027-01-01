// =============================================================================
// mods/model_bones.cpp -- see model_bones.h
// =============================================================================
#include "model_bones.h"

#include <algorithm>
#include <array>
#include <atomic>
#include <chrono>
#include <cmath>
#include <cstring>
#include <memory>
#include <mutex>
#include <sstream>

#include <rex/cvar.h>
#include <rex/logging.h>

REXCVAR_DEFINE_BOOL(mod_model_proportions, true, "CrashMoM",
                    "Characters from mods keep their own proportions; false = pulled into the shape of the "
                    "character they replace (src/mods/model_bones.cpp)");

REXCVAR_DEFINE_BOOL(debug_mod_faces, false, "CrashMoM",
                    "Debug: log what the face of a mod's character is measured as, five times a second "
                    "(src/mods/model_bones.cpp)");

namespace model_bones {
namespace {

using game_models::Vec3;

constexpr size_t kKeyPoints = 4;   // points compared to know a mesh
constexpr size_t kMostJoints = 256;

// The game's matrices: a point is a ROW, x' = p x M; the last row moves.
struct Matrix {
  float m[16];
};
Matrix operator*(const Matrix& a, const Matrix& b) {
  Matrix r;
  for (int i = 0; i < 4; ++i) {
    for (int j = 0; j < 4; ++j) {
      float s = 0;
      for (int k = 0; k < 4; ++k) s += a.m[i * 4 + k] * b.m[k * 4 + j];
      r.m[i * 4 + j] = s;
    }
  }
  return r;
}
// The inverse of a matrix that turns, stretches and moves (last column 0 0 0 1).
Matrix Inverse(const Matrix& a) {
  const float* m = a.m;
  const float c00 = m[5] * m[10] - m[6] * m[9], c01 = m[6] * m[8] - m[4] * m[10], c02 = m[4] * m[9] - m[5] * m[8];
  const float det = m[0] * c00 + m[1] * c01 + m[2] * c02;
  const float d = std::fabs(det) > 1e-20f ? 1 / det : 0;
  Matrix r{};
  r.m[0] = c00 * d;
  r.m[1] = (m[2] * m[9] - m[1] * m[10]) * d;
  r.m[2] = (m[1] * m[6] - m[2] * m[5]) * d;
  r.m[4] = c01 * d;
  r.m[5] = (m[0] * m[10] - m[2] * m[8]) * d;
  r.m[6] = (m[2] * m[4] - m[0] * m[6]) * d;
  r.m[8] = c02 * d;
  r.m[9] = (m[1] * m[8] - m[0] * m[9]) * d;
  r.m[10] = (m[0] * m[5] - m[1] * m[4]) * d;
  for (int j = 0; j < 3; ++j) r.m[12 + j] = -(m[12] * r.m[j] + m[13] * r.m[4 + j] + m[14] * r.m[8 + j]);
  r.m[15] = 1;
  return r;
}
// A direction / distance through the turning part.
Vec3 Through(Vec3 v, const Matrix& a) {
  return {v.x * a.m[0] + v.y * a.m[4] + v.z * a.m[8], v.x * a.m[1] + v.y * a.m[5] + v.z * a.m[9],
          v.x * a.m[2] + v.y * a.m[6] + v.z * a.m[10]};
}
Vec3 Place(const Matrix& a) { return {a.m[12], a.m[13], a.m[14]}; }
void SetPlace(Matrix* a, Vec3 v) { a->m[12] = v.x, a->m[13] = v.y, a->m[14] = v.z; }
Vec3 Minus(Vec3 a, Vec3 b) { return {a.x - b.x, a.y - b.y, a.z - b.z}; }
float Length(Vec3 v) { return std::sqrt(v.x * v.x + v.y * v.y + v.z * v.z); }

struct Joint {
  int parent = -1;
  bool root = false;      // above the hips: moves by the ratio of the hip heights
  Matrix rest;            // the game's rest pose
  Matrix back;            // the MODEL'S rest pose, undone
  Vec3 game_bone;         // from the parent to here at rest, seen from the parent: the game's
  Vec3 model_bone;        // ... and the model's
  float ratio = 1;        // the two lengths
};
struct Character {
  uint32_t count = 0;                  // the mesh's points
  std::array<uint8_t, kKeyPoints * 12> key{};  // its first ones, as the game has them
  std::vector<Joint> joints;
  float height = 1;                    // the hip heights' ratio
  bool own_lengths = false;
  // The faces (model_bones.h).
  struct Face {
    int group = 0;
    bool blink = false;
    float at[3] = {};  // open, raise, tilt
    uint32_t first = 0, count = 0;
  };
  std::vector<Face> faces;
  struct Group {
    bool compares[3] = {};  // which of the three its faces differ in
    bool blinks = false;
    int shown = -1;         // the face shown now, and since when
    double since = 0;
  };
  std::vector<Group> groups;
  game_models::FaceMarks marks;
  double said = 0;  // (debug_mod_faces)
  // How far this one opens its mouth when it talks (model_bones.h), and when.
  float widest = 0;
  double widest_at = 0;
  int head = -1, jaw = -1, brow[2] = {-1, -1};
};

// Where each expression stands: how open, raised, tilted. 1 = as far as the
// game's own faces usually go (kFull).
struct Expression {
  const char* name;
  float at[3];
};
constexpr Expression kExpressions[] = {
    {"neutral", {0, 0, 0}},       {"talk", {0.4f, 0, 0}},         {"open", {0.8f, 0, 0}},
    {"shout", {1.3f, 0, 0}},      {"annoyed", {0, -0.3f, -0.5f}}, {"angry", {0.2f, -0.6f, -1}},
    {"worried", {0.1f, 0.2f, 0.7f}}, {"sad", {0, -0.2f, 1}},      {"surprised", {0.4f, 1, 0}},
    {"shocked", {1, 1.2f, 0.2f}},
};
// These, in parts of the way from the chin to the brows.
constexpr float kFull[3] = {0.22f, 0.10f, 0.08f};

// "eyes worried" -> the group and the face. False = not a face.
bool ReadFace(const std::string& name, std::string* group, Character::Face* f) {
  // (Blender adds ".001" to a name it has already; "_" works like a space.)
  std::string text = name.substr(0, name.find('.'));
  std::replace(text.begin(), text.end(), '_', ' ');
  std::istringstream words(text);
  std::string expression;
  if (!(words >> *group >> expression)) return false;
  f->blink = expression == "blink";
  if (f->blink) return true;
  for (const Expression& e : kExpressions) {
    if (expression != e.name) continue;
    std::copy(e.at, e.at + 3, f->at);
    return true;
  }
  return false;
}

std::mutex g_mutex;  // files can be made on two threads
std::vector<std::unique_ptr<Character>> g_characters;
std::atomic<size_t> g_ready{0};  // how many of them the game thread may read
std::array<Character*, 256> g_list{};

float LoadF(const uint8_t* p) {
  const uint32_t v = uint32_t(p[0]) << 24 | uint32_t(p[1]) << 16 | uint32_t(p[2]) << 8 | p[3];
  float f;
  std::memcpy(&f, &v, 4);
  return f;
}
void StoreF(uint8_t* p, float f) {
  uint32_t v;
  std::memcpy(&v, &f, 4);
  p[0] = uint8_t(v >> 24), p[1] = uint8_t(v >> 16), p[2] = uint8_t(v >> 8), p[3] = uint8_t(v);
}

bool SameJoints(const Character& a, const Character& b) {
  if (a.joints.size() != b.joints.size()) return false;
  for (size_t i = 0; i < a.joints.size(); ++i) {
    const Joint &x = a.joints[i], &y = b.joints[i];
    if (x.parent != y.parent || std::memcmp(&x.rest, &y.rest, sizeof(Matrix)) != 0 ||
        std::memcmp(&x.back, &y.back, sizeof(Matrix)) != 0) {
      return false;
    }
  }
  return true;
}

}  // namespace

bool Register(pure3d::Node* mesh, const game_models::Model& model, const game_models::Skeleton& skeleton,
              const game_models::FaceMarks& marks) {
  const size_t n = skeleton.names.size();
  if (!n || n > kMostJoints || model.places.size() != model.joints.size()) return false;
  auto c = std::make_unique<Character>();
  c->joints.resize(n);
  // Where the model has each of the game's joints; those it lacks follow later.
  std::vector<Vec3> place(n);
  std::vector<char> has(n);
  bool moved = false;
  for (size_t i = 0; i < n; ++i) {
    Joint& j = c->joints[i];
    j.parent = i ? skeleton.parents[i] : -1;
    if (j.parent >= int(i)) return false;  // (parents always come first)
    std::memcpy(j.rest.m, skeleton.rest[i].data(), sizeof(j.rest.m));
    const auto it = std::find(model.joints.begin(), model.joints.end(), skeleton.names[i]);
    if (it == model.joints.end()) continue;
    has[i] = 1;
    place[i] = model.places[size_t(it - model.joints.begin())];
    moved = moved || Length(Minus(place[i], Place(j.rest))) > 0.004f;
  }
  c->own_lengths = moved;
  std::vector<std::string> groups;
  for (const game_models::Piece& p : model.pieces) {
    Character::Face f;
    std::string group;
    if (!ReadFace(p.name, &group, &f)) continue;
    f.first = p.first;
    f.count = p.count;
    const auto it = std::find(groups.begin(), groups.end(), group);
    f.group = int(it - groups.begin());
    if (it == groups.end()) groups.push_back(group);
    c->faces.push_back(f);
  }
  if (!marks.found) c->faces.clear();
  c->marks = marks;
  c->groups.resize(groups.size());
  for (const Character::Face& f : c->faces) {
    Character::Group& g = c->groups[size_t(f.group)];
    g.blinks |= f.blink;
    for (int k = 0; k < 3; ++k) g.compares[k] |= !f.blink && f.at[k] != 0;
  }
  if (!moved && c->faces.empty()) return false;
  // The hips (the joint both legs hang from, or any the model has) give the height.
  const auto find = [&](const char* name) {
    const auto it = std::find(skeleton.names.begin(), skeleton.names.end(), name);
    return it == skeleton.names.end() ? -1 : int(it - skeleton.names.begin());
  };
  c->head = find("Head");
  c->jaw = find("Jaw");
  c->brow[0] = find("Brow_L");
  c->brow[1] = find("Brow_R");
  if (c->head < 0 || c->jaw < 0 || c->brow[0] < 0 || c->brow[1] < 0) c->faces.clear();
  for (const char* name : {"Hip_L", "Pelvis", "Character_Root"}) {
    const int hip = find(name);
    if (hip < 0 || !has[size_t(hip)] || Place(c->joints[size_t(hip)].rest).y < 0.05f) continue;
    c->height = place[size_t(hip)].y / Place(c->joints[size_t(hip)].rest).y;
    break;
  }
  for (size_t i = 0; i < n; ++i) {
    Joint& j = c->joints[i];
    const Vec3 game = Place(j.rest);
    if (j.parent < 0) {
      j.root = true;
      place[i] = has[i] ? place[i] : game;
    } else {
      const Joint& up = c->joints[size_t(j.parent)];
      // Roots: the joints down to Character_Root (Motion, Balance, Grapple...).
      j.root = up.root && skeleton.names[size_t(j.parent)] != "Character_Root";
      const Matrix unturn = Inverse(up.rest);
      j.game_bone = Through(Minus(game, Place(up.rest)), unturn);
      if (!has[i]) {
        // Not in the model (an ear, a brow): beside its parent as in the game.
        const Vec3 d = Minus(game, Place(up.rest));
        const Vec3 p = place[size_t(j.parent)];
        const float s = j.root ? c->height : 1;
        place[i] = {p.x + d.x * s, p.y + d.y * s, p.z + d.z * s};
      }
      j.model_bone = Through(Minus(place[i], place[size_t(j.parent)]), unturn);
      const float a = Length(j.game_bone), b = Length(j.model_bone);
      j.ratio = j.root ? c->height : a > 0.01f ? std::clamp(b / a, 0.25f, 4.0f) : 1;
    }
    Matrix mine = j.rest;
    SetPlace(&mine, place[i]);
    j.back = Inverse(mine);
  }

  // Its key, and a number of points no other character has.
  std::lock_guard lock(g_mutex);
  for (int extra = 0; extra < 64; ++extra) {
    if (!game_models::MeshKey(*mesh, kKeyPoints, &c->count, c->key.data())) return false;
    const auto twin = std::find_if(g_characters.begin(), g_characters.end(), [&](const auto& o) {
      return o->count == c->count && o->key == c->key;
    });
    if (twin == g_characters.end()) break;
    if (SameJoints(**twin, *c)) return true;  // the same mesh in another file
    game_models::AddUnusedPoint(mesh);
  }
  if (g_characters.size() >= g_list.size()) return false;
  g_list[g_characters.size()] = c.get();
  g_characters.push_back(std::move(c));
  g_ready.store(g_characters.size(), std::memory_order_release);
  return true;
}

namespace {

const Character* Find(uint32_t count, const uint8_t* points) {
  const size_t ready = g_ready.load(std::memory_order_acquire);
  for (size_t i = 0; i < ready; ++i) {
    if (g_list[i]->count == count && std::memcmp(g_list[i]->key.data(), points, g_list[i]->key.size()) == 0) return g_list[i];
  }
  return nullptr;
}

Matrix JointNow(const Character& c, int joint, const uint8_t* matrices) {
  Matrix m;
  for (int k = 0; k < 16; ++k) m.m[k] = LoadF(matrices + size_t(joint) * 64 + size_t(k) * 4);
  return c.joints[size_t(joint)].rest * m;
}
// The original face now: open, raise, tilt (model_bones.h).
void Measure(const Character& c, const uint8_t* matrices, float out[3]) {
  // A point of the face, moved by its joint, seen from the head as it was at rest.
  const Matrix from_head = Inverse(JointNow(c, c.head, matrices)) * c.joints[size_t(c.head)].rest;
  const auto now = [&](int joint, Vec3 rest) {
    const Matrix m = Inverse(c.joints[size_t(joint)].rest) * JointNow(c, joint, matrices) * from_head;
    const Vec3 v = Through(rest, m);
    return Vec3{v.x + m.m[12], v.y + m.m[13], v.z + m.m[14]};
  };
  const game_models::FaceMarks& f = c.marks;
  const float size = std::max(0.02f, (f.brow_in[0].y + f.brow_in[1].y) / 2 - f.chin.y);
  float in = 0, outer = 0;
  for (int side = 0; side < 2; ++side) {
    in += (now(c.brow[side], f.brow_in[side]).y - f.brow_in[side].y) / 2;
    outer += (now(c.brow[side], f.brow_out[side]).y - f.brow_out[side].y) / 2;
  }
  // (Cartoon faces go far beyond: no further than the faces to choose from.)
  out[0] = (f.chin.y - now(c.jaw, f.chin).y) / size / kFull[0];
  out[1] = (in + outer) / 2 / size / kFull[1];
  out[2] = (in - outer) / size / kFull[2];
  for (int k = 0; k < 3; ++k) out[k] = std::clamp(out[k], -1.3f, 1.5f);
}

}  // namespace

void HideFaces(uint32_t count, const uint8_t* points, const uint8_t* matrices, uint8_t* out) {
  Character* c = const_cast<Character*>(Find(count, points));  // (only the game thread changes it)
  if (!c || c->faces.empty()) return;
  float face[3];
  Measure(*c, matrices, face);
  // Blinking: an eighth of a second every few, not to a beat.
  using namespace std::chrono;
  const double now = duration<double>(steady_clock::now().time_since_epoch()).count();
  // Some talk with a wide mouth, some (Coco) hardly move the jaw: "open" counts
  // against the widest of the last seconds. Below kStill it's no talking.
  constexpr float kStill = 0.12f;
  c->widest *= float(std::exp2(-std::clamp(now - c->widest_at, 0.0, 60.0) / 8));  // (half after 8 seconds)
  c->widest_at = now;
  c->widest = std::max({c->widest, face[0], kStill});
  face[0] = std::max(face[0], face[0] / c->widest * 0.9f);
  const double beat = std::fmod(now, 11.3);
  const bool blink = beat < 0.12 || (beat > 3.9 && beat < 4.02) || (beat > 7.1 && beat < 7.22);
  for (size_t g = 0; g < c->groups.size(); ++g) {
    Character::Group& group = c->groups[g];
    const auto far_off = [&](const Character::Face& f) {
      float sum = 0;
      for (int k = 0; k < 3; ++k) {
        if (group.compares[k]) sum += (face[k] - f.at[k]) * (face[k] - f.at[k]);
      }
      return sum;
    };
    int best = -1, blinking = -1;
    for (size_t i = 0; i < c->faces.size(); ++i) {
      const Character::Face& f = c->faces[i];
      if (size_t(f.group) != g) continue;
      if (f.blink) blinking = int(i);
      else if (best < 0 || far_off(f) < far_off(c->faces[size_t(best)])) best = int(i);
    }
    // No flicker between two that are about as near: a new one has to be clearly
    // nearer, and a face stays at least a tenth of a second.
    if (best >= 0 && best != group.shown &&
        (group.shown < 0 || (now - group.since > 0.1 &&
                             far_off(c->faces[size_t(best)]) + 0.02f < far_off(c->faces[size_t(group.shown)])))) {
      group.shown = best;
      group.since = now;
    }
    const int shown = blink && blinking >= 0 ? blinking : group.shown;
    for (size_t i = 0; i < c->faces.size(); ++i) {
      const Character::Face& f = c->faces[i];
      if (size_t(f.group) != g || int(i) == shown || size_t(f.first) + f.count > count) continue;
      for (uint32_t k = 1; k < f.count; ++k) std::memcpy(out + (size_t(f.first) + k) * 12, out + size_t(f.first) * 12, 12);
    }
  }
  if (REXCVAR_GET(debug_mod_faces)) {
    if (now - c->said > 0.1) {
      c->said = now;
      std::string shown;
      for (const Character::Group& g : c->groups) shown += fmt::format(" {}", g.shown);
      REXLOG_INFO("Mod faces: {} points: open {:.2f}, raise {:.2f}, tilt {:.2f} -> faces{}", count, face[0], face[1],
                  face[2], shown);
    }
  }
}

const uint8_t* MatricesFor(uint32_t count, const uint8_t* points, const uint8_t* matrices) {
  const Character* c = Find(count, points);
  if (!c || !c->own_lengths || !REXCVAR_GET(mod_model_proportions)) return nullptr;
  static std::array<uint8_t, kMostJoints * 64> out;
  static std::array<Matrix, kMostJoints> game, mine;  // each joint now: the game's, the model's
  for (size_t i = 0; i < c->joints.size(); ++i) {
    const Joint& j = c->joints[i];
    Matrix m;
    for (int k = 0; k < 16; ++k) m.m[k] = LoadF(matrices + i * 64 + size_t(k) * 4);
    game[i] = j.rest * m;
    mine[i] = game[i];  // it turns the same
    if (j.parent >= 0) {
      const size_t up = size_t(j.parent);
      const Vec3 now = Through(Minus(Place(game[i]), Place(game[up])), Inverse(game[up]));
      // The model's bone + what the animation adds to the game's. In a cutscene
      // the joints above the hips also carry WHERE the character is in the
      // scene, many steps away: only a step's length of it is the body's.
      const Vec3 add = Minus(now, j.game_bone);
      const float far_away = Length(add);
      const float r = far_away > 0.5f ? 1 + (j.ratio - 1) * 0.5f / far_away : j.ratio;
      const Vec3 bone{j.model_bone.x + add.x * r, j.model_bone.y + add.y * r, j.model_bone.z + add.z * r};
      const Vec3 d = Through(bone, mine[up]), p = Place(mine[up]);
      SetPlace(&mine[i], {p.x + d.x, p.y + d.y, p.z + d.z});
    }
    const Matrix r = j.back * mine[i];
    for (int k = 0; k < 16; ++k) StoreF(&out[i * 64 + size_t(k) * 4], r.m[k]);
  }
  return out.data();
}

}  // namespace model_bones
