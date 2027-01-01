// =============================================================================
// mods/model_mods.cpp -- see model_mods.h
// =============================================================================
#include "model_mods.h"

#include <chrono>
#include <map>
#include <memory>
#include <mutex>
#include <set>

#include <rex/logging.h>

#include "game_models.h"
#include "model_bones.h"
#include "mods.h"

namespace model_mods {
namespace {

using pure3d::Bytes;
using pure3d::Chunk;
using pure3d::Node;

// The mods' models by mesh name (small letters); the last mod's wins. Read
// once, at the first file that wants it (Crash's mesh is in nine files).
struct Offer {
  mods::File file;
  std::once_flag once;
  bool good = false;
  game_models::Model model;
};
std::map<std::string, std::unique_ptr<Offer>> g_offers;

const game_models::Model* ModelOf(Offer& o) {
  std::call_once(o.once, [&o] {
    mods::Bytes file;
    std::string error;
    if (!mods::Read(o.file, &file)) return;  // (says so itself)
    o.good = game_models::ReadGlb(file, &o.model, &error);
    if (!o.good) REXLOG_WARN("Mods: {} {}", mods::Describe(o.file), error);
    else REXLOG_INFO("Mods: {}: {} points, {} triangles, {} joints, picture {} x {}", mods::Describe(o.file),
                     o.model.points.size(), o.model.corners.size() / 3, o.model.joints.size(), o.model.picture.width,
                     o.model.picture.height);
  });
  return o.good ? &o.model : nullptr;
}

}  // namespace

bool Register() {
  for (const mods::File& f : mods::FindIn("models/")) {
    if (!f.name.ends_with(".glb")) {
      REXLOG_WARN("Mods: {} isn't a .glb: not used", mods::Describe(f));
      continue;
    }
    std::string key = f.name.substr(f.name.rfind('/') + 1);
    key.resize(key.size() - 4);
    auto offer = std::make_unique<Offer>();
    offer->file = f;
    g_offers[key] = std::move(offer);
  }
  return !g_offers.empty();
}

bool Patch(const std::string& file_name, const Bytes& original, Bytes* patched) {
  if (g_offers.empty()) return false;
  Chunk root;
  std::vector<Chunk> top;
  if (!pure3d::Parse(original, &root, &top)) return false;
  const auto find = [&](uint32_t id, const std::string& name) {
    for (size_t i = 0; i < top.size(); ++i) {
      if (top[i].id == id && pure3d::NameOf(original, top[i]) == name) return int(i);
    }
    return -1;
  };
  std::map<size_t, Bytes> changed;  // index in `top` -> the new chunk
  for (size_t i = 0; i < top.size(); ++i) {
    if (top[i].id != game_models::kChunkMesh && top[i].id != game_models::kChunkSkinnedMesh) continue;
    const std::string name(pure3d::NameOf(original, top[i]));
    const auto offer = g_offers.find(mods::Lower(name));
    if (offer == g_offers.end()) continue;
    const game_models::Model* model = ModelOf(*offer->second);
    if (!model) continue;
    const auto start = std::chrono::steady_clock::now();
    Node mesh = pure3d::ToNode(original, top[i]);
    game_models::Skeleton skeleton;
    if (const int s = find(game_models::kChunkSkeleton, game_models::SkeletonOf(mesh)); s >= 0) {
      skeleton = game_models::SkeletonFrom(pure3d::ToNode(original, top[size_t(s)]));
    }
    const game_models::FaceMarks marks = game_models::MarksOf(mesh, skeleton.names);  // (of the original)
    game_models::Report report;
    std::string error;
    if (!game_models::Replace(&mesh, *model, skeleton.names, &report, &error)) {
      REXLOG_WARN("Mods: {} doesn't replace {} in {}: {}", mods::Describe(offer->second->file), name, file_name, error);
      continue;
    }
    const bool own_lengths = report.own_bones && model_bones::Register(&mesh, *model, skeleton, marks);
    changed[i] = pure3d::ToBytes(mesh);
    // Its picture: into the texture its material shows.
    std::string texture;
    if (!model->picture.rgba.empty()) {
      const int shader = find(game_models::kChunkShader, report.shader);
      if (shader >= 0) texture = game_models::TextureOf(pure3d::ToNode(original, top[size_t(shader)]));
      const int at = texture.empty() ? -1 : find(game_pictures::kChunkTexture, texture);
      Node t;
      if (at >= 0) t = pure3d::ToNode(original, top[size_t(at)]);
      if (at >= 0 && game_pictures::Replace(&t, model->picture, true)) {
        changed[size_t(at)] = pure3d::ToBytes(t);
        // The original's bumps would lie all wrong on it: an even normal map.
        const std::string bumps = game_models::TextureOf(pure3d::ToNode(original, top[size_t(shader)]), "BUMP");
        if (const int b = bumps.empty() ? -1 : find(game_pictures::kChunkTexture, bumps); b >= 0) {
          game_pictures::Picture even{32, 32, Bytes(32 * 32 * 4)};
          for (size_t k = 0; k < even.rgba.size(); k += 4) {
            even.rgba[k] = even.rgba[k + 1] = 128;
            even.rgba[k + 2] = even.rgba[k + 3] = 255;
          }
          Node n = pure3d::ToNode(original, top[size_t(b)]);
          if (game_pictures::Replace(&n, even, true)) changed[size_t(b)] = pure3d::ToBytes(n);
        }
      } else {
        REXLOG_WARN("Mods: {}: its picture has no place in {} (material {}, texture {})",
                    mods::Describe(offer->second->file), file_name, report.shader, texture.empty() ? "none" : texture);
      }
    }
    const double ms = std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - start).count();
    REXLOG_INFO("Mods: {} -> {} in {} in {:.0f} ms (texture {}, bones: {}{}{})", mods::Describe(offer->second->file),
                name, file_name, ms, texture.empty() ? "as it was" : texture,
                skeleton.names.empty() ? "none" : own_lengths ? "its own, own lengths" : report.own_bones ? "its own" : "from the original's nearest points",
                report.missing_joint.empty() ? "" : ", the game has no joint " + report.missing_joint,
                report.fitted ? fmt::format(", fitted: scaled by {:.4f}", report.scale) : "");
  }
  if (changed.empty()) return false;
  Bytes children;
  children.reserve(original.size());
  for (size_t i = 0; i < top.size(); ++i) {
    if (const auto it = changed.find(i); it != changed.end()) {
      children.insert(children.end(), it->second.begin(), it->second.end());
    } else {
      children.insert(children.end(), original.begin() + ptrdiff_t(top[i].offset),
                      original.begin() + ptrdiff_t(top[i].offset + top[i].total_size));
    }
  }
  *patched = pure3d::WithChildren(original, root, children);
  return true;
}

}  // namespace model_mods
