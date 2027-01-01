// =============================================================================
// mods/game_models.cpp -- see game_models.h
// =============================================================================
#include "game_models.h"

#include <algorithm>
#include <array>
#include <cmath>
#include <cstdio>
#include <cstring>
#include <limits>
#include <map>
#include <utility>

#include "json_lite.h"

// stb_image (from the SDK's source tree), private to this file: a model's
// pictures are PNG or JPEG.
#define STB_IMAGE_STATIC
#define STB_IMAGE_IMPLEMENTATION
#define STBI_ONLY_PNG
#define STBI_ONLY_JPEG
#include "stb_image.h"

namespace game_models {
namespace {

using json_lite::Value;
using pure3d::Node;

// The children of a part (game_models.h).
enum : uint32_t {
  kPart = 0x10020, kBox = 0x10003, kBall = 0x10004, kPoints = 0x10005, kNormals = 0x10006, kUvs = 0x10007,
  kColours = 0x10008, kCorners = 0x1000A, kBones = 0x1000B, kWeights = 0x1000C, kBoneList = 0x1000D, kPackedNormals = 0x10010, kShapes = 0x121305,
  kTangents = 0x10015, kBinormals = 0x10016, kPointAnimation = 0x121204,
};
// A part's numbers after its shader's name.
enum { kPartFormat = 1, kPartPoints = 2, kPartCorners = 3, kPartBones = 4 };

// The game's draw buffers count with 16 bits.
constexpr size_t kMostPoints = 65000;
constexpr uint32_t kSmallestPicture = 64, kLargestPicture = 1024;

Vec3 operator-(Vec3 a, Vec3 b) { return {a.x - b.x, a.y - b.y, a.z - b.z}; }
Vec3 operator+(Vec3 a, Vec3 b) { return {a.x + b.x, a.y + b.y, a.z + b.z}; }
Vec3 operator*(Vec3 a, float s) { return {a.x * s, a.y * s, a.z * s}; }
float Dot(Vec3 a, Vec3 b) { return a.x * b.x + a.y * b.y + a.z * b.z; }
Vec3 Cross(Vec3 a, Vec3 b) { return {a.y * b.z - a.z * b.y, a.z * b.x - a.x * b.z, a.x * b.y - a.y * b.x}; }
Vec3 Unit(Vec3 a, Vec3 otherwise = {0, 1, 0}) {
  const float l = std::sqrt(Dot(a, a));
  return l > 1e-12f ? a * (1 / l) : otherwise;
}

// ---- numbers in chunks ------------------------------------------------------

float GetFloat(const uint8_t* p) {
  const uint32_t v = pure3d::Le32(p);
  float f;
  std::memcpy(&f, &v, 4);
  return f;
}
void PutFloat(Bytes& out, float f) {
  uint32_t v;
  std::memcpy(&v, &f, 4);
  pure3d::PutLe32(out, v);
}
void PutVec(Bytes& out, Vec3 v) {
  PutFloat(out, v.x);
  PutFloat(out, v.y);
  PutFloat(out, v.z);
}
const Node* Child(const Node& n, uint32_t id) {
  for (const Node& c : n.children) {
    if (c.id == id) return &c;
  }
  return nullptr;
}
Node* Child(Node& n, uint32_t id) { return const_cast<Node*>(Child(std::as_const(n), id)); }
std::vector<Vec3> Vectors(const Node* n) {
  std::vector<Vec3> out;
  if (!n || n->data.size() < 4) return out;
  const size_t count = std::min<size_t>(pure3d::Le32(n->data.data()), (n->data.size() - 4) / 12);
  for (size_t i = 0; i < count; ++i) {
    const uint8_t* p = &n->data[4 + 12 * i];
    out.push_back({GetFloat(p), GetFloat(p + 4), GetFloat(p + 8)});
  }
  return out;
}
// Where a part's numbers start (after u32 0 and the shader's name).
size_t PartFields(const Node& part) { return part.data.size() < 5 ? 0 : 5 + size_t(part.data[4]); }
bool PartOk(const Node& part) { return PartFields(part) && part.data.size() >= PartFields(part) + 16; }
std::string PartShader(const Node& part) {
  if (!PartOk(part)) return "";
  const std::string name(reinterpret_cast<const char*>(&part.data[5]), part.data[4]);
  return name.substr(0, name.find('\0'));
}

// ---- .glb -------------------------------------------------------------------

struct Matrix {  // column by column, as in glTF
  std::array<double, 16> m{1, 0, 0, 0, 0, 1, 0, 0, 0, 0, 1, 0, 0, 0, 0, 1};
};
Matrix operator*(const Matrix& a, const Matrix& b) {
  Matrix r;
  for (int c = 0; c < 4; ++c) {
    for (int l = 0; l < 4; ++l) {
      double s = 0;
      for (int k = 0; k < 4; ++k) s += a.m[size_t(k * 4 + l)] * b.m[size_t(c * 4 + k)];
      r.m[size_t(c * 4 + l)] = s;
    }
  }
  return r;
}
Vec3 Turned(const Matrix& a, Vec3 v, double w) {
  const auto line = [&](size_t l) { return float(a.m[l] * v.x + a.m[4 + l] * v.y + a.m[8 + l] * v.z + a.m[12 + l] * w); };
  return {line(0), line(1), line(2)};
}
double Determinant(const Matrix& a) {
  const auto& m = a.m;
  return m[0] * (m[5] * m[10] - m[9] * m[6]) - m[4] * (m[1] * m[10] - m[9] * m[2]) + m[8] * (m[1] * m[6] - m[5] * m[2]);
}
// Normals turn with the matrix of cofactors (right for stretched objects too).
Vec3 TurnedNormal(const Matrix& a, Vec3 n) {
  const Vec3 x{float(a.m[0]), float(a.m[1]), float(a.m[2])}, y{float(a.m[4]), float(a.m[5]), float(a.m[6])},
      z{float(a.m[8]), float(a.m[9]), float(a.m[10])};
  const float side = Determinant(a) < 0 ? -1.0f : 1.0f;
  return Unit((Cross(y, z) * n.x + Cross(z, x) * n.y + Cross(x, y) * n.z) * side);
}

class Glb {
 public:
  Glb(std::span<const uint8_t> file, Model* out, std::string* error) : file_(file), out_(out), error_(error) {}

  bool Read() {
    if (file_.size() < 20 || std::memcmp(file_.data(), "glTF", 4) != 0) return Fail("isn't a .glb model");
    if (pure3d::Le32(&file_[4]) != 2) return Fail("is an old kind of .glb (only version 2 works)");
    const size_t json_size = pure3d::Le32(&file_[12]);
    if (json_size > file_.size() - 20 || pure3d::Le32(&file_[16]) != 0x4E4F534A) return Fail("is damaged");
    if (!json_lite::Reader::Read({reinterpret_cast<const char*>(&file_[20]), json_size}, &j_)) return Fail("is damaged");
    if (const size_t at = 20 + json_size; at + 8 <= file_.size()) {
      binary_ = file_.subspan(at + 8, std::min<size_t>(pure3d::Le32(&file_[at]), file_.size() - at - 8));
    }
    for (const Value& e : j_["extensionsRequired"].items) {
      if (e.text != "KHR_materials_unlit" && e.text != "KHR_texture_transform") {
        return Fail("uses " + e.text + ": export it without compression");
      }
    }
    const Value& scene = j_["scenes"][size_t(std::max(0, j_["scene"].Int(0)))];
    if (scene) {
      for (const Value& n : scene["nodes"].items) {
        if (!AddNode(n.Int(), Matrix{}, 0)) return false;
      }
    } else {
      for (size_t i = 0; i < j_["meshes"].items.size(); ++i) {
        if (!AddMesh(j_["meshes"][i], Matrix{}, -1)) return false;
      }
    }
    if (out_->corners.empty()) return Fail("has no triangles in it");
    if (out_->points.size() > kMostPoints) {
      return Fail("has " + std::to_string(out_->points.size()) + " points: the game can draw " +
                  std::to_string(kMostPoints) + " (reduce it, in Blender with the Decimate modifier)");
    }
    for (const int n : joint_nodes_) out_->places.push_back(places_[n]);
    // Into the game's mirrored space (game_models.h).
    for (Vec3& p : out_->places) p.z = -p.z;
    for (Point& p : out_->points) {
      p.position.z = -p.position.z;
      p.normal.z = -p.normal.z;
    }
    for (Shape& shape : out_->shapes) {
      for (auto& [point, by] : shape.moves) by.z = -by.z;
    }
    for (size_t i = 0; i + 2 < out_->corners.size(); i += 3) std::swap(out_->corners[i + 1], out_->corners[i + 2]);
    return MakePicture();
  }

 private:
  bool Fail(const std::string& why) {
    *error_ = why;
    return false;
  }

  bool AddNode(int index, const Matrix& above, int depth) {
    const Value& n = j_["nodes"][size_t(index)];
    if (index < 0 || !n || depth > 64) return Fail("is damaged");
    Matrix here;
    if (const Value& m = n["matrix"]; m.items.size() == 16) {
      for (size_t i = 0; i < 16; ++i) here.m[i] = m[i].Num();
    } else {
      const Value &t = n["translation"], &r = n["rotation"], &s = n["scale"];
      const double x = r[size_t(0)].Num(), y = r[1].Num(), z = r[2].Num(), w = r[3].Num(1);
      const double sx = s[size_t(0)].Num(1), sy = s[1].Num(1), sz = s[2].Num(1);
      here.m = {(1 - 2 * (y * y + z * z)) * sx, 2 * (x * y + z * w) * sx, 2 * (x * z - y * w) * sx, 0,
                2 * (x * y - z * w) * sy, (1 - 2 * (x * x + z * z)) * sy, 2 * (y * z + x * w) * sy, 0,
                2 * (x * z + y * w) * sz, 2 * (y * z - x * w) * sz, (1 - 2 * (x * x + y * y)) * sz, 0,
                t[size_t(0)].Num(), t[1].Num(), t[2].Num(), 1};
    }
    const Matrix now = above * here;
    places_[index] = Turned(now, {0, 0, 0}, 1);
    if (const int mesh = n["mesh"].Int(); mesh >= 0) {
      // (A model with a skeleton: its points are where the rest pose has them,
      // whatever its object says: glTF's rule.)
      const size_t first = out_->points.size();
      if (!AddMesh(j_["meshes"][size_t(mesh)], n["skin"] ? Matrix{} : now, n["skin"].Int())) return false;
      out_->pieces.push_back({n["name"].text, uint32_t(first), uint32_t(out_->points.size() - first)});
    }
    for (const Value& c : n["children"].items) {
      if (!AddNode(c.Int(), now, depth + 1)) return false;
    }
    return true;
  }

  // The numbers of an accessor, `wide` per entry (missing ones = 0).
  bool Numbers(int index, size_t wide, std::vector<float>* out) {
    const Value& a = j_["accessors"][size_t(index)];
    if (index < 0 || !a) return Fail("is damaged");
    const std::string& type = a["type"].text;
    const size_t have = type == "SCALAR" ? 1 : type == "VEC2" ? 2 : type == "VEC3" ? 3 : type == "VEC4" ? 4 : 0;
    const double count = a["count"].Num();
    const bool shares = a["normalized"].Num() != 0;
    if (!have || count < 0 || count > 5e6) return Fail("is damaged");
    const Value& sparse = a["sparse"];
    if (!sparse || a["bufferView"]) {
      if (!Entries(a, a["componentType"].Int(), have, size_t(count), wide, shares, out)) return false;
    } else {
      out->assign(size_t(count) * wide, wide == 4 ? 1.0f : 0.0f);
    }
    if (!sparse) return true;
    // "Sparse": only some entries, by number (Blender writes shape keys so).
    const double some = sparse["count"].Num();
    std::vector<float> which, values;
    if (some < 0 || some > count ||
        !Entries(sparse["indices"], sparse["indices"]["componentType"].Int(), 1, size_t(some), 1, false, &which) ||
        !Entries(sparse["values"], a["componentType"].Int(), have, size_t(some), wide, shares, &values)) {
      return Fail("is damaged");
    }
    for (size_t i = 0; i < which.size(); ++i) {
      if (which[i] < 0 || which[i] >= float(count)) return Fail("is damaged");
      std::copy_n(&values[i * wide], wide, &(*out)[size_t(which[i]) * wide]);
    }
    return true;
  }

  // `count` entries of `have` numbers from where `at` says (a buffer view + an offset).
  bool Entries(const Value& at, int kind, size_t have, size_t count, size_t wide, bool shares, std::vector<float>* out) {
    const size_t bytes = kind == 5126 || kind == 5125 ? 4 : kind == 5123 || kind == 5122 ? 2 : 1;
    const Value& view = j_["bufferViews"][size_t(std::max(0, at["bufferView"].Int(0)))];
    if (view["buffer"].Int(0) != 0) return Fail("is damaged");
    const double at_d = view["byteOffset"].Num() + at["byteOffset"].Num();
    const double stride_d = view["byteStride"].Num(double(have * bytes));
    if (at_d < 0 || stride_d < 0 || stride_d > 4096 ||
        (count && at_d + stride_d * double(count - 1) + double(have * bytes) > double(binary_.size()))) {
      return Fail("is damaged");
    }
    out->assign(count * wide, wide == 4 ? 1.0f : 0.0f);
    for (size_t i = 0; i < count; ++i) {
      const uint8_t* p = &binary_[size_t(at_d) + size_t(stride_d) * i];
      for (size_t k = 0; k < have && k < wide; ++k, p += bytes) {
        float v = 0;
        if (kind == 5126) v = GetFloat(p);
        else if (kind == 5125) v = float(pure3d::Le32(p));
        else if (kind == 5123) v = float(p[0] | p[1] << 8) / (shares ? 65535.0f : 1.0f);
        else if (kind == 5122) v = float(int16_t(p[0] | p[1] << 8)) / (shares ? 32767.0f : 1.0f);
        else if (kind == 5121) v = float(p[0]) / (shares ? 255.0f : 1.0f);
        else v = float(int8_t(p[0])) / (shares ? 127.0f : 1.0f);
        if (!std::isfinite(v)) return Fail("is damaged");
        (*out)[i * wide + k] = v;
      }
    }
    return true;
  }

  // The place of a skin's joints in Model::joints (added if new).
  std::vector<int> JointsOfSkin(int skin) {
    std::vector<int> out;
    if (skin < 0) return out;
    for (const Value& n : j_["skins"][size_t(skin)]["joints"].items) {
      const std::string& name = j_["nodes"][size_t(std::max(0, n.Int()))]["name"].text;
      auto it = std::find(out_->joints.begin(), out_->joints.end(), name);
      if (it == out_->joints.end()) {
        it = out_->joints.insert(it, name);
        joint_nodes_.push_back(n.Int());
      }
      out.push_back(int(it - out_->joints.begin()));
    }
    return out;
  }

  bool AddMesh(const Value& mesh, const Matrix& place, int skin) {
    const std::vector<int> joints = JointsOfSkin(skin);
    for (const Value& p : mesh["primitives"].items) {
      if (p["mode"].Int(4) != 4) continue;  // lines, loose points
      const Value& has = p["attributes"];
      std::vector<float> position, normal, uv, colour, corner, joint, weight;
      if (!Numbers(has["POSITION"].Int(), 3, &position)) return false;
      const size_t count = position.size() / 3;
      if (has["NORMAL"] && !Numbers(has["NORMAL"].Int(), 3, &normal)) return false;
      if (has["TEXCOORD_0"] && !Numbers(has["TEXCOORD_0"].Int(), 2, &uv)) return false;
      if (has["COLOR_0"] && !Numbers(has["COLOR_0"].Int(), 4, &colour)) return false;
      if (!joints.empty() && has["JOINTS_0"] && has["WEIGHTS_0"] &&
          (!Numbers(has["JOINTS_0"].Int(), 4, &joint) || !Numbers(has["WEIGHTS_0"].Int(), 4, &weight))) {
        return false;
      }
      if (p["indices"]) {
        if (!Numbers(p["indices"].Int(), 1, &corner)) return false;
      } else {
        for (size_t i = 0; i < count; ++i) corner.push_back(float(i));
      }
      const size_t first = out_->points.size(), first_corner = out_->corners.size();
      const bool flip = Determinant(place) < 0;
      for (size_t i = 0; i < count; ++i) {
        Point q;
        q.position = Turned(place, {position[3 * i], position[3 * i + 1], position[3 * i + 2]}, 1);
        if (normal.size() >= 3 * i + 3) q.normal = TurnedNormal(place, {normal[3 * i], normal[3 * i + 1], normal[3 * i + 2]});
        if (uv.size() >= 2 * i + 2) q.u = uv[2 * i], q.v = uv[2 * i + 1];
        if (colour.size() >= 4 * i + 4) {
          const auto byte = [&](size_t k) { return uint32_t(std::clamp(colour[4 * i + k], 0.0f, 1.0f) * 255 + 0.5f); };
          q.colour = byte(3) << 24 | byte(0) << 16 | byte(1) << 8 | byte(2);
        }
        if (joint.size() >= 4 * i + 4 && weight.size() >= 4 * i + 4) {
          for (size_t k = 0; k < 4; ++k) {
            const float w = weight[4 * i + k], n = joint[4 * i + k];
            if (w <= 0 || n < 0 || size_t(n) >= joints.size()) continue;
            q.joint[k] = joints[size_t(n)];
            q.weight[k] = w;
          }
        }
        out_->points.push_back(q);
      }
      // Its shape keys; one of a name in several objects is one shape.
      for (size_t t = 0; t < p["targets"].items.size(); ++t) {
        std::vector<float> by;
        if (!p["targets"][t]["POSITION"]) continue;
        if (!Numbers(p["targets"][t]["POSITION"].Int(), 3, &by)) return false;
        const std::string& name = mesh["extras"]["targetNames"][t].text;
        auto shape = std::find_if(out_->shapes.begin(), out_->shapes.end(), [&](const Shape& s) { return s.name == name; });
        if (shape == out_->shapes.end()) shape = out_->shapes.insert(shape, Shape{name, {}});
        for (size_t i = 0; i < count && 3 * i + 2 < by.size(); ++i) {
          const Vec3 v = Turned(place, {by[3 * i], by[3 * i + 1], by[3 * i + 2]}, 0);
          if (Dot(v, v) > 1e-12f) shape->moves.push_back({uint32_t(first + i), v});
        }
      }
      out_->has_colours |= !colour.empty();
      for (size_t i = 0; i + 2 < corner.size(); i += 3) {
        uint32_t c[3];
        for (size_t k = 0; k < 3; ++k) {
          if (corner[i + k] < 0 || size_t(corner[i + k]) >= count) return Fail("is damaged");
          c[k] = uint32_t(first + size_t(corner[i + k]));
        }
        if (flip) std::swap(c[1], c[2]);
        out_->corners.insert(out_->corners.end(), c, c + 3);
      }
      if (normal.empty()) SmoothNormals(first, first_corner);
      uses_.push_back({p["material"].Int(), first, out_->points.size(), first_corner, out_->corners.size()});
    }
    return true;
  }

  void SmoothNormals(size_t first, size_t first_corner) {
    for (size_t i = first_corner; i + 2 < out_->corners.size(); i += 3) {
      Point *a = &out_->points[out_->corners[i]], *b = &out_->points[out_->corners[i + 1]], *c = &out_->points[out_->corners[i + 2]];
      const Vec3 n = Cross(b->position - a->position, c->position - a->position);
      for (Point* p : {a, b, c}) p->normal = p->normal + n;
    }
    for (size_t i = first; i < out_->points.size(); ++i) out_->points[i].normal = Unit(out_->points[i].normal);
  }

  // One material's picture: its texture x its colour, or a small plain field.
  bool Field(int material, game_pictures::Picture* out) {
    const Value& m = j_["materials"][size_t(std::max(0, material))];
    const Value& pbr = m["pbrMetallicRoughness"];
    double factor[4] = {1, 1, 1, 1};
    for (size_t i = 0; material >= 0 && i < 4 && i < pbr["baseColorFactor"].items.size(); ++i) {
      factor[i] = pbr["baseColorFactor"][i].Num(1);
    }
    // (glTF's plain colours are linear light, its pictures aren't.)
    double tint[4];
    for (int i = 0; i < 4; ++i) tint[i] = i == 3 ? factor[i] : std::pow(std::clamp(factor[i], 0.0, 1.0), 1 / 2.2);
    const int texture = material >= 0 ? pbr["baseColorTexture"]["index"].Int() : -1;
    if (texture >= 0) {
      const int image = j_["textures"][size_t(texture)]["source"].Int();
      const Value& img = j_["images"][size_t(std::max(0, image))];
      const int view_index = img["bufferView"].Int();
      const Value& view = j_["bufferViews"][size_t(std::max(0, view_index))];
      const double at = view["byteOffset"].Num(), size = view["byteLength"].Num();
      if (image < 0 || view_index < 0) return Fail("has a picture outside the file: export it as one .glb");
      if (at < 0 || size <= 0 || at + size > double(binary_.size())) return Fail("is damaged");
      int w = 0, h = 0, n = 0;
      stbi_uc* rgba = stbi_load_from_memory(&binary_[size_t(at)], int(size), &w, &h, &n, 4);
      if (!rgba) return Fail("has a picture that is neither PNG nor JPEG");
      out->width = uint32_t(w);
      out->height = uint32_t(h);
      out->rgba.assign(rgba, rgba + size_t(w) * size_t(h) * 4);
      stbi_image_free(rgba);
    } else {
      out->width = out->height = 8;
      out->rgba.assign(8 * 8 * 4, 255);
    }
    for (size_t i = 0; i < out->rgba.size(); ++i) {
      if (tint[i % 4] < 0.999) out->rgba[i] = uint8_t(out->rgba[i] * tint[i % 4] + 0.5);
    }
    // Solid unless the material asks for see-through parts.
    if (material < 0 || m["alphaMode"].text.empty() || m["alphaMode"].text == "OPAQUE") {
      for (size_t i = 3; i < out->rgba.size(); i += 4) out->rgba[i] = 255;
    }
    return true;
  }

  bool MakePicture() {
    std::vector<int> materials;
    for (const Use& u : uses_) {
      if (std::find(materials.begin(), materials.end(), u.material) == materials.end()) materials.push_back(u.material);
    }
    if (materials.size() == 1 && materials[0] < 0) return true;  // no materials at all: the original's texture
    std::vector<game_pictures::Picture> fields(materials.size());
    uint32_t side = 8;
    for (size_t i = 0; i < materials.size(); ++i) {
      if (!Field(materials[i], &fields[i])) return false;
      side = std::max({side, fields[i].width, fields[i].height});
    }
    if (materials.size() == 1) {
      // (Sizes the game's smaller copies work with: 64, 128 ... 1024.)
      const auto size = [](uint32_t s) {
        uint32_t p = kSmallestPicture;
        while (p < s && p < kLargestPicture) p *= 2;
        return p;
      };
      out_->picture = game_pictures::Resized(fields[0], size(fields[0].width), size(fields[0].height));
      return true;
    }
    // A square of fields, one per material.
    uint32_t across = 1;
    while (across * across < materials.size()) across *= 2;
    uint32_t cell = 16;
    while (cell < side && cell * across < kLargestPicture) cell *= 2;
    if (cell < 16) return Fail("has too many materials");
    const uint32_t whole = cell * across;
    out_->picture = {whole, whole, Bytes(size_t(whole) * whole * 4, 255)};
    for (size_t i = 0; i < fields.size(); ++i) {
      const game_pictures::Picture f = game_pictures::Resized(fields[i], cell, cell);
      const uint32_t x = uint32_t(i % across) * cell, y = uint32_t(i / across) * cell;
      for (uint32_t row = 0; row < cell; ++row) {
        std::copy_n(&f.rgba[size_t(row) * cell * 4], size_t(cell) * 4, &out_->picture.rgba[(size_t(y + row) * whole + x) * 4]);
      }
    }
    // The texture positions into their field, half a pixel or more inside it
    // (the smaller copies of the picture mix neighbours: keep 2 pixels away).
    const float edge = 2.0f / float(cell);
    std::vector<char> done(out_->points.size());
    for (const Use& u : uses_) {
      const size_t i = size_t(std::find(materials.begin(), materials.end(), u.material) - materials.begin());
      for (size_t c = u.corner; c + 2 < u.corner_end; c += 3) {
        // A repeating texture: each triangle back into the first repeat.
        float low_u = 1e30f, low_v = 1e30f;
        for (size_t k = 0; k < 3; ++k) {
          const Point& p = out_->points[out_->corners[c + k]];
          low_u = std::min(low_u, p.u);
          low_v = std::min(low_v, p.v);
        }
        low_u = std::floor(low_u + 1e-4f);
        low_v = std::floor(low_v + 1e-4f);
        for (size_t k = 0; k < 3; ++k) {
          uint32_t& index = out_->corners[c + k];
          if (done[index]) continue;
          Point& p = out_->points[index];
          p.u = (float(i % across) + std::clamp(p.u - low_u, edge, 1 - edge)) / float(across);
          p.v = (float(i / across) + std::clamp(p.v - low_v, edge, 1 - edge)) / float(across);
          done[index] = 1;
        }
      }
    }
    return true;
  }

  struct Use { int material; size_t point, point_end, corner, corner_end; };
  std::span<const uint8_t> file_, binary_;
  Value j_;
  std::vector<Use> uses_;
  std::map<int, Vec3> places_;    // node -> where it is
  std::vector<int> joint_nodes_;  // Model::joints -> node
  Model* out_;
  std::string* error_;
};

struct Box {
  Vec3 low{1e30f, 1e30f, 1e30f}, high{-1e30f, -1e30f, -1e30f};
  void Add(Vec3 p) {
    low = {std::min(low.x, p.x), std::min(low.y, p.y), std::min(low.z, p.z)};
    high = {std::max(high.x, p.x), std::max(high.y, p.y), std::max(high.z, p.z)};
  }
  Vec3 size() const { return high - low; }
  Vec3 middle() const { return (low + high) * 0.5f; }
};
void SetBounds(Node& n, const Box& box) {
  for (Node& c : n.children) {
    if (c.id == kBox) {
      c.data.clear();
      PutVec(c.data, box.low);
      PutVec(c.data, box.high);
    } else if (c.id == kBall) {
      c.data.clear();
      PutVec(c.data, box.middle());
      PutFloat(c.data, std::sqrt(Dot(box.size(), box.size())) / 2);
    }
  }
}

// The nearest of many points: a grid of cells, searched ring by ring.
class Nearest {
 public:
  explicit Nearest(const std::vector<Vec3>& points) : points_(points) {
    for (const Vec3& p : points) box_.Add(p);
    const Vec3 s = box_.size();
    step_ = std::max({s.x, s.y, s.z, 1e-6f}) / kSide;
    cells_.resize(kSide * kSide * kSide);
    for (uint32_t i = 0; i < points.size(); ++i) {
      cells_[Cell(At(points[i].x - box_.low.x), At(points[i].y - box_.low.y), At(points[i].z - box_.low.z))].push_back(i);
    }
  }
  uint32_t Find(Vec3 p) const {
    const int x = At(p.x - box_.low.x), y = At(p.y - box_.low.y), z = At(p.z - box_.low.z);
    uint32_t best = 0;
    float least = std::numeric_limits<float>::max();
    for (int r = 0; r < kSide; ++r) {
      for (int k = std::max(0, z - r); k <= std::min(kSide - 1, z + r); ++k) {
        for (int j = std::max(0, y - r); j <= std::min(kSide - 1, y + r); ++j) {
          for (int i = std::max(0, x - r); i <= std::min(kSide - 1, x + r); ++i) {
            if (std::max({std::abs(i - x), std::abs(j - y), std::abs(k - z)}) != r) continue;
            for (const uint32_t n : cells_[Cell(i, j, k)]) {
              const Vec3 d = points_[n] - p;
              if (const float far_off = Dot(d, d); far_off < least) least = far_off, best = n;
            }
          }
        }
      }
      // Everything in the next ring is at least this far (for a point inside
      // the box; outside it, further still).
      if (least < float(r) * step_ * float(r) * step_) break;
    }
    return best;
  }

 private:
  static constexpr int kSide = 24;
  int At(float v) const { return std::clamp(int(v / step_), 0, kSide - 1); }
  static size_t Cell(int x, int y, int z) { return size_t((z * kSide + y) * kSide + x); }
  const std::vector<Vec3>& points_;
  Box box_;
  float step_ = 1;
  std::vector<std::vector<uint32_t>> cells_;
};

}  // namespace

bool ReadGlb(std::span<const uint8_t> file, Model* out, std::string* error) {
  *out = {};
  return Glb(file, out, error).Read();
}

std::vector<std::string> ShadersOf(const Node& mesh) {
  std::vector<std::string> out;
  for (const Node& c : mesh.children) {
    if (c.id == kPart) out.push_back(PartShader(c));
  }
  return out;
}

std::string TextureOf(const Node& shader, const char* what) {
  for (const Node& c : shader.children) {
    if (c.id != 0x11002 || c.data.size() < 5 || std::strncmp(reinterpret_cast<const char*>(c.data.data()), what, 4) != 0) continue;
    const std::string name(reinterpret_cast<const char*>(&c.data[5]), std::min<size_t>(c.data[4], c.data.size() - 5));
    return name.substr(0, name.find('\0'));
  }
  return "";
}

std::string SkeletonOf(const Node& mesh) {
  const size_t at = pure3d::NameEnd(mesh) + 4;  // (after u32 3)
  if (mesh.id != kChunkSkinnedMesh || mesh.data.size() <= at || mesh.data.size() < at + 1 + mesh.data[at]) return "";
  const std::string name(reinterpret_cast<const char*>(&mesh.data[at + 1]), mesh.data[at]);
  return name.substr(0, name.find('\0'));
}

Skeleton SkeletonFrom(const Node& skeleton) {
  Skeleton out;
  for (const Node& c : skeleton.children) {
    const size_t at = pure3d::NameEnd(c);
    if (c.id != 0x23001 || c.data.size() < at + 68) continue;
    // u32 parent, then its place seen from the parent: 16 floats.
    std::array<float, 16> m;
    for (size_t k = 0; k < 16; ++k) m[k] = GetFloat(&c.data[at + 4 + 4 * k]);
    const size_t parent = pure3d::NodeLe32(c, at), index = out.names.size();
    if (index && parent < index) {
      const std::array<float, 16>& p = out.rest[parent];
      std::array<float, 16> w{};
      for (size_t l = 0; l < 4; ++l) {
        for (size_t k = 0; k < 4; ++k) {
          for (size_t q = 0; q < 4; ++q) w[l * 4 + k] += m[l * 4 + q] * p[q * 4 + k];
        }
      }
      m = w;
    }
    out.names.emplace_back(pure3d::NodeName(c));
    out.parents.push_back(int(parent));
    out.rest.push_back(m);
  }
  return out;
}

namespace {
// The part with the most points gives a replaced mesh its material and bones.
template <class N>
N* BiggestPart(N& mesh) {
  N* best = nullptr;
  size_t most = 0;
  for (N& c : mesh.children) {
    if (c.id != kPart || !PartOk(c)) continue;
    const size_t count = Vectors(Child(c, kPoints)).size();
    if (!best || count > most) best = &c, most = count;
  }
  return best;
}
}  // namespace

FaceMarks MarksOf(const Node& mesh, const std::vector<std::string>& joints) {
  FaceMarks out;
  const Node* part = BiggestPart(mesh);
  if (!part) return out;
  const Node *bones = Child(*part, kBones), *weights = Child(*part, kWeights), *list = Child(*part, kBoneList);
  const std::vector<Vec3> points = Vectors(Child(*part, kPoints));
  if (!bones || !weights || !list || bones->data.size() < 4 + points.size() * 4 ||
      weights->data.size() < 4 + points.size() * 12) {
    return out;
  }
  // The points a joint moves more than any other does.
  const auto moved_by = [&](const char* name) {
    std::vector<Vec3> found;
    const auto it = std::find(joints.begin(), joints.end(), name);
    if (it == joints.end()) return found;
    for (size_t i = 0; i < points.size(); ++i) {
      const size_t place = 4 + size_t(bones->data[4 + 4 * i + 3]) * 4;  // (the most important is the last byte)
      if (place + 4 > list->data.size() || GetFloat(&weights->data[4 + 12 * i]) < 0.5f) continue;
      if (pure3d::Le32(&list->data[place]) == uint32_t(it - joints.begin())) found.push_back(points[i]);
    }
    return found;
  };
  const std::vector<Vec3> jaw = moved_by("Jaw");
  if (jaw.empty()) return out;
  // The point furthest to the front (-Z): it drops when the jaw turns. (The
  // lowest one lies right under Coco's jaw joint: it goes back, not down.)
  out.chin = *std::min_element(jaw.begin(), jaw.end(), [](Vec3 a, Vec3 b) { return a.z < b.z; });
  for (int side = 0; side < 2; ++side) {
    const std::vector<Vec3> brow = moved_by(side ? "Brow_R" : "Brow_L");
    if (brow.empty()) return out;
    const auto [in, outer] = std::minmax_element(brow.begin(), brow.end(), [](Vec3 a, Vec3 b) { return std::abs(a.x) < std::abs(b.x); });
    out.brow_in[side] = *in;
    out.brow_out[side] = *outer;
  }
  out.found = true;
  return out;
}

bool MeshKey(const Node& mesh, size_t points, uint32_t* count, uint8_t* key) {
  const Node* part = BiggestPart(mesh);
  const Node* p = part ? Child(*part, kPoints) : nullptr;
  if (!p || p->data.size() < 4 + points * 12) return false;
  *count = pure3d::Le32(p->data.data());
  for (size_t i = 0; i < points * 12; ++i) key[i] = p->data[4 + (i ^ 3)];  // each number turned round
  return true;
}

void AddUnusedPoint(Node* mesh) {
  Node* part = BiggestPart(*mesh);
  if (!part) return;
  // Every list with one entry a point: its last entry again.
  for (Node& c : part->children) {
    const size_t size = c.id == kPoints || c.id == kNormals || c.id == kTangents || c.id == kBinormals || c.id == kWeights ? 12
                        : c.id == kUvs ? 8 : c.id == kColours || c.id == kBones ? 4 : c.id == kPackedNormals ? 1 : 0;
    if (!size || c.data.size() < 4 + size) continue;
    const Bytes last(c.data.end() - ptrdiff_t(size), c.data.end());
    c.data.insert(c.data.end(), last.begin(), last.end());
    pure3d::SetNodeLe32(c, 0, pure3d::Le32(c.data.data()) + 1);
  }
  const size_t at = PartFields(*part) + 4 * kPartPoints;
  pure3d::SetNodeLe32(*part, at, pure3d::NodeLe32(*part, at) + 1);
}

// SHAPES. The game moves the original's points by number (game_models.h): on
// another model those are any points at all, and it came out covered in spikes.
// So each is replaced by the model's shape key of that name, or by none. Aku
// Aku's twenty, as measured by what they move ("shape 7" works for all):
constexpr const char* kAkuShapes[] = {
    "frown",        "smile",        "wide",         "narrow",         "talk 1",         "talk 2",        "lower lid right",
    "lower lid left", "lid right",  "lid left",     "look in right",  "look out right", "look in left",  "look out left",
    "worried brow right", "angry brow right", "angry brow left", "worried brow left", "squash",         "stretch"};

void ReplaceShapes(Node* mesh, const Model& model) {
  for (Node& all : mesh->children) {
    if (all.id != kShapes) continue;
    const bool aku = all.children.size() == std::size(kAkuShapes);
    for (size_t i = 0; i < all.children.size(); ++i) {
      if (all.children[i].children.empty()) continue;
      Bytes& d = all.children[i].children[0].data;
      if (d.size() < 12) continue;
      const Shape* shape = nullptr;
      for (const Shape& s : model.shapes) {
        if (s.name == "shape " + std::to_string(i) || (aku && s.name == kAkuShapes[i])) shape = &s;
      }
      d.resize(8);  // u32 0, "POS"
      // (Never an empty list: a point that moves by nothing.)
      const std::vector<std::pair<uint32_t, Vec3>> none{{0, {}}};
      const auto& moves = shape && !shape->moves.empty() ? shape->moves : none;
      pure3d::PutLe32(d, uint32_t(moves.size()));
      for (const auto& [point, by] : moves) {
        pure3d::PutLe32(d, point);
        PutVec(d, by);
      }
    }
  }
}

bool Replace(Node* mesh, const Model& model, const std::vector<std::string>& joints, Report* report,
             std::string* error) {
  std::vector<Node*> parts;
  Box was;
  for (Node& c : mesh->children) {
    if (c.id != kPart) continue;
    if (!PartOk(c) || Child(c, kPointAnimation)) {
      *error = "the game's model moves its points one by one: that kind can't be replaced yet";
      return false;
    }
    parts.push_back(&c);
    for (const Vec3& p : Vectors(Child(c, kPoints))) was.Add(p);
  }
  if (parts.empty() || was.low.x > was.high.x) {
    *error = "the game's model has nothing to replace";
    return false;
  }
  Node& part = *BiggestPart(*mesh);
  report->shader = PartShader(part);

  // A model of about the original's size stays where it is; any other (made
  // in other units, off its place) is scaled to its height and stood there.
  std::vector<Point> points = model.points;
  Box now;
  for (const Point& p : points) now.Add(p.position);
  const float ratio = std::max(now.size().y, 1e-6f) / std::max(was.size().y, 1e-6f);
  const Vec3 off = now.middle() - was.middle();
  if (model.joints.empty() && (ratio < 0.5f || ratio > 2.0f || Dot(off, off) > Dot(was.size(), was.size()))) {
    report->fitted = true;
    report->scale = 1 / ratio;
    const Vec3 from{now.middle().x, now.low.y, now.middle().z}, to{was.middle().x, was.low.y, was.middle().z};
    for (Point& p : points) p.position = (p.position - from) * report->scale + to;
    now = {};
    for (const Point& p : points) now.Add(p.position);
  }

  const size_t count = points.size();
  const auto start = [&](Node& n) -> Bytes& {
    n.data.clear();
    pure3d::PutLe32(n.data, uint32_t(count));
    return n.data;
  };
  // Along the texture, for normal maps.
  std::vector<Vec3> tangent(count), binormal(count);
  if (Child(part, kTangents) || Child(part, kBinormals)) {
    for (size_t i = 0; i + 2 < model.corners.size(); i += 3) {
      const uint32_t* c = &model.corners[i];
      const Point &a = points[c[0]], &b = points[c[1]], &d = points[c[2]];
      const Vec3 e = b.position - a.position, f = d.position - a.position;
      // (v upwards, as the game has it)
      const float u1 = b.u - a.u, v1 = a.v - b.v, u2 = d.u - a.u, v2 = a.v - d.v, area = u1 * v2 - u2 * v1;
      if (std::abs(area) < 1e-12f) continue;
      const Vec3 t = (e * v2 - f * v1) * (1 / area), s = (f * u1 - e * u2) * (1 / area);
      for (int k = 0; k < 3; ++k) {
        tangent[c[k]] = tangent[c[k]] + t;
        binormal[c[k]] = binormal[c[k]] + s;
      }
    }
    for (size_t i = 0; i < count; ++i) {
      const Vec3 n = points[i].normal;
      const Vec3 aside = std::abs(n.y) < 0.9f ? Vec3{0, 1, 0} : Vec3{1, 0, 0};
      tangent[i] = Unit(tangent[i] - n * Dot(n, tangent[i]), Unit(Cross(aside, n)));
      const Vec3 b = Cross(n, tangent[i]);
      binormal[i] = Dot(b, binormal[i]) < 0 ? b * -1 : b;
    }
  }
  const std::vector<Vec3> old_points = Vectors(Child(part, kPoints)), old_normals = Vectors(Child(part, kNormals));
  std::vector<uint32_t> near_point(count), near_normal(count);
  // The model's own bones, if the game's skeleton has all of them.
  std::vector<uint32_t> bone_list;     // the part's: joints of the game's skeleton
  std::vector<int> place_of(model.joints.size(), -1);  // model joint -> its place in bone_list
  if (Child(part, kBones) && !model.joints.empty()) {
    report->own_bones = true;
    for (const Point& p : points) {
      if (p.weight[0] + p.weight[1] + p.weight[2] + p.weight[3] <= 0) report->own_bones = false;
      for (int k = 0; k < 4; ++k) {
        if (p.joint[k] < 0 || place_of[size_t(p.joint[k])] >= 0) continue;
        const std::string& name = model.joints[size_t(p.joint[k])];
        const auto it = std::find(joints.begin(), joints.end(), name);
        if (it == joints.end()) {
          report->own_bones = false;
          report->missing_joint = name;
          continue;
        }
        place_of[size_t(p.joint[k])] = int(bone_list.size());
        bone_list.push_back(uint32_t(it - joints.begin()));
      }
    }
    if (bone_list.size() > 255) report->own_bones = false;
  }
  if (Child(part, kBones) && !report->own_bones) {
    const Nearest nearest(old_points);
    for (size_t i = 0; i < count; ++i) near_point[i] = nearest.Find(points[i].position);
  }
  if (Child(part, kPackedNormals) && !old_normals.empty()) {
    const Nearest nearest(old_normals);
    for (size_t i = 0; i < count; ++i) near_normal[i] = nearest.Find(points[i].normal);
  }
  // `size` bytes a point, from the original's point near_*[i].
  const auto copied = [&](Node& n, const std::vector<uint32_t>& from, size_t size) {
    const Bytes old = n.data;
    Bytes& d = start(n);
    for (size_t i = 0; i < count; ++i) {
      const size_t at = 4 + size_t(from[i]) * size;
      for (size_t k = 0; k < size; ++k) d.push_back(at + k < old.size() ? old[at + k] : 0);
    }
  };
  for (Node& c : part.children) {
    switch (c.id) {
      case kPoints: for (Bytes& d = start(c); const Point& p : points) PutVec(d, p.position); break;
      case kNormals: for (Bytes& d = start(c); const Point& p : points) PutVec(d, p.normal); break;
      case kTangents: for (Bytes& d = start(c); const Vec3& v : tangent) PutVec(d, v); break;
      case kBinormals: for (Bytes& d = start(c); const Vec3& v : binormal) PutVec(d, v); break;
      case kUvs: {
        const uint32_t channel = c.data.size() >= 8 ? pure3d::Le32(&c.data[4]) : 0;
        Bytes& d = start(c);
        pure3d::PutLe32(d, channel);
        for (const Point& p : points) {
          PutFloat(d, p.u);
          PutFloat(d, 1 - p.v);  // the game counts from the picture's bottom
        }
        break;
      }
      case kColours: {
        Bytes& d = start(c);
        for (const Point& p : points) {
          uint32_t colour = p.colour;
          if (!model.has_colours) {
            // The game doesn't light these: soft light from above, baked in.
            const uint32_t v = uint32_t(255 * std::clamp(0.78f + 0.22f * p.normal.y + 0.06f * p.normal.x, 0.0f, 1.0f));
            colour = 0xFF000000 | v << 16 | v << 8 | v;
          }
          pure3d::PutLe32(d, colour);
        }
        break;
      }
      case kBones:
      case kWeights: {
        if (!report->own_bones) {
          copied(c, near_point, c.id == kBones ? 4 : 12);
          break;
        }
        Bytes& d = start(c);
        for (const Point& p : points) {
          // The most important first; the weights add up to 1.
          int order[4] = {0, 1, 2, 3};
          std::sort(order, order + 4, [&](int a, int b) { return p.weight[a] > p.weight[b]; });
          const float sum = p.weight[0] + p.weight[1] + p.weight[2] + p.weight[3];
          if (c.id == kWeights) {
            for (int k = 0; k < 3; ++k) PutFloat(d, p.weight[order[k]] / sum);
          } else {
            for (int k = 3; k >= 0; --k) {
              const int joint = p.joint[order[k]];
              d.push_back(joint < 0 ? 0 : uint8_t(place_of[size_t(joint)]));
            }
          }
        }
        break;
      }
      case kBoneList:
        if (!report->own_bones) break;
        c.data.clear();
        pure3d::PutLe32(c.data, uint32_t(bone_list.size()));
        for (const uint32_t b : bone_list) pure3d::PutLe32(c.data, b);
        break;
      case kPackedNormals: copied(c, near_normal, 1); break;
      case kCorners:
        c.data.clear();
        pure3d::PutLe32(c.data, uint32_t(model.corners.size()));
        for (const uint32_t i : model.corners) pure3d::PutLe32(c.data, i);
        break;
      default: break;
    }
  }
  const size_t fields = PartFields(part);
  pure3d::SetNodeLe32(part, fields + 4 * kPartPoints, uint32_t(count));
  pure3d::SetNodeLe32(part, fields + 4 * kPartCorners, uint32_t(model.corners.size()));
  if (report->own_bones && part.data.size() >= fields + 4 * kPartBones + 4) {
    pure3d::SetNodeLe32(part, fields + 4 * kPartBones, uint32_t(bone_list.size()));
  }
  SetBounds(part, now);
  // The other parts stay (the game may look for them) with triangles of no size.
  for (Node* other : parts) {
    if (other == &part) continue;
    Node* corners = Child(*other, kCorners);
    if (!corners) continue;
    std::fill(corners->data.begin() + std::min<ptrdiff_t>(4, ptrdiff_t(corners->data.size())), corners->data.end(), uint8_t(0));
  }
  ReplaceShapes(mesh, model);
  SetBounds(*mesh, now);
  return true;
}

// ---- a game model as .glb ---------------------------------------------------

bool WriteGlb(const Node& mesh, const std::vector<Bytes>& pictures, Bytes* out) {
  Bytes binary;
  std::string views, accessors, primitives, materials, images, textures;
  int view_count = 0, accessor_count = 0, image_count = 0, material_count = 0;
  const auto comma = [](std::string& s) { if (!s.empty()) s += ","; };
  const auto view = [&](const Bytes& d) {
    while (binary.size() % 4) binary.push_back(0);
    comma(views);
    views += "{\"buffer\":0,\"byteOffset\":" + std::to_string(binary.size()) + ",\"byteLength\":" + std::to_string(d.size()) + "}";
    binary.insert(binary.end(), d.begin(), d.end());
    return view_count++;
  };
  const auto accessor = [&](const Bytes& d, size_t count, int kind, const char* type, const std::string& more = "") {
    const int v = view(d);
    comma(accessors);
    accessors += "{\"bufferView\":" + std::to_string(v) + ",\"componentType\":" + std::to_string(kind) + ",\"count\":" +
                 std::to_string(count) + ",\"type\":\"" + type + "\"" + more + "}";
    return std::to_string(accessor_count++);
  };
  size_t index = 0;
  for (const Node& part : mesh.children) {
    if (part.id != kPart) continue;
    const size_t this_part = index++;
    const std::vector<Vec3> points = Vectors(Child(part, kPoints)), normals = Vectors(Child(part, kNormals));
    const Node *uvs = Child(part, kUvs), *colours = Child(part, kColours), *corners = Child(part, kCorners);
    if (points.empty() || !corners || corners->data.size() < 4) continue;
    Box box;
    Bytes d;
    for (Vec3 p : points) {
      p.z = -p.z;  // (out of the game's mirrored space)
      box.Add(p);
      PutVec(d, p);
    }
    char bounds[200];
    std::snprintf(bounds, sizeof(bounds), ",\"min\":[%.9g,%.9g,%.9g],\"max\":[%.9g,%.9g,%.9g]", double(box.low.x), double(box.low.y),
                  double(box.low.z), double(box.high.x), double(box.high.y), double(box.high.z));
    std::string has = "\"POSITION\":" + accessor(d, points.size(), 5126, "VEC3", bounds);
    if (normals.size() == points.size()) {
      d.clear();
      for (const Vec3& n : normals) PutVec(d, Unit({n.x, n.y, -n.z}));
      has += ",\"NORMAL\":" + accessor(d, normals.size(), 5126, "VEC3");
    }
    if (uvs && uvs->data.size() >= 8 + points.size() * 8) {
      d.clear();
      for (size_t i = 0; i < points.size(); ++i) {
        PutFloat(d, GetFloat(&uvs->data[8 + 8 * i]));
        PutFloat(d, 1 - GetFloat(&uvs->data[12 + 8 * i]));
      }
      has += ",\"TEXCOORD_0\":" + accessor(d, points.size(), 5126, "VEC2");
    }
    if (colours && colours->data.size() >= 4 + points.size() * 4) {
      d.clear();
      for (size_t i = 0; i < points.size(); ++i) {
        const uint8_t* c = &colours->data[4 + 4 * i];
        d.insert(d.end(), {c[2], c[1], c[0], c[3]});
      }
      has += ",\"COLOR_0\":" + accessor(d, points.size(), 5121, "VEC4", ",\"normalized\":true");
    }
    Bytes list(corners->data.begin() + 4, corners->data.end());
    for (size_t i = 0; i + 12 <= list.size(); i += 12) std::swap_ranges(&list[i + 4], &list[i + 8], &list[i + 8]);
    const std::string indices = accessor(list, list.size() / 4, 5125, "SCALAR");
    std::string look;
    if (this_part < pictures.size() && !pictures[this_part].empty()) {
      const int v = view(pictures[this_part]);
      comma(images);
      images += "{\"bufferView\":" + std::to_string(v) + ",\"mimeType\":\"image/png\"}";
      comma(textures);
      textures += "{\"source\":" + std::to_string(image_count) + "}";
      look = "\"baseColorTexture\":{\"index\":" + std::to_string(image_count++) + "},";
    }
    comma(materials);
    materials += "{\"name\":\"" + PartShader(part) + "\",\"doubleSided\":true,\"pbrMetallicRoughness\":{" + look +
                 "\"metallicFactor\":0,\"roughnessFactor\":1}}";
    comma(primitives);
    primitives += "{\"attributes\":{" + has + "},\"indices\":" + indices + ",\"material\":" + std::to_string(material_count++) + "}";
  }
  if (primitives.empty()) return false;
  while (binary.size() % 4) binary.push_back(0);
  const std::string name(pure3d::NodeName(mesh));
  std::string json = "{\"asset\":{\"version\":\"2.0\",\"generator\":\"Mind over Recomp Mod Kit\"},\"scene\":0,\"scenes\":[{\"nodes\":[0]}],"
                     "\"nodes\":[{\"mesh\":0,\"name\":\"" + name + "\"}],\"meshes\":[{\"name\":\"" + name + "\",\"primitives\":[" +
                     primitives + "]}],\"materials\":[" + materials + "]," +
                     (images.empty() ? "" : "\"images\":[" + images + "],\"textures\":[" + textures + "],") + "\"accessors\":[" +
                     accessors + "],\"bufferViews\":[" + views + "],\"buffers\":[{\"byteLength\":" + std::to_string(binary.size()) + "}]}";
  while (json.size() % 4) json += ' ';
  out->clear();
  out->insert(out->end(), {'g', 'l', 'T', 'F'});
  pure3d::PutLe32(*out, 2);
  pure3d::PutLe32(*out, uint32_t(12 + 8 + json.size() + 8 + binary.size()));
  pure3d::PutLe32(*out, uint32_t(json.size()));
  pure3d::PutLe32(*out, 0x4E4F534A);
  out->insert(out->end(), json.begin(), json.end());
  pure3d::PutLe32(*out, uint32_t(binary.size()));
  pure3d::PutLe32(*out, 0x004E4942);
  out->insert(out->end(), binary.begin(), binary.end());
  return true;
}

}  // namespace game_models
