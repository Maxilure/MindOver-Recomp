// =============================================================================
// mods/texture_mods.cpp -- see texture_mods.h
// =============================================================================
#include "texture_mods.h"

#include <algorithm>
#include <atomic>
#include <chrono>
#include <functional>
#include <map>
#include <memory>
#include <mutex>
#include <set>
#include <unordered_map>
#include <vector>

#include <rex/cvar.h>
#include <rex/logging.h>

#include "../data/data_patcher.h"
#include "../data/pure3d.h"
#include "game_pictures.h"
#include "model_mods.h"
#include "mods.h"

REXCVAR_DEFINE_BOOL(debug_mod_textures, false, "CrashMoM",
                    "Debug: log every texture a mod replaces, in every file, with its picture id "
                    "(src/mods/texture_mods.cpp)");

namespace texture_mods {
namespace {

using pure3d::Bytes;
using pure3d::Chunk;
using pure3d::Node;
using game_pictures::Picture;
using game_pictures::PictureId;

// The mods' pictures by name (small letters, no ".png"): in load order.
struct Offer {
  mods::File file;
  std::string id;  // "@..." = only the picture with this id; empty = every one
};
std::unordered_map<std::string, std::vector<Offer>> g_offers;  // filled by Register, then read-only

std::mutex g_mutex;                 // for the two below (packages can be made on two threads)
std::set<std::string> g_used;       // offers that found their texture, logged once each
std::set<std::string> g_unreadable; // pictures that couldn't be decoded, logged once each

// The mod's picture, decoded. False = said so in the log, once.
bool Decode(const mods::File& file, Picture* out) {
  std::string error;
  mods::Bytes png;
  if (!mods::Read(file, &png)) return false;  // (says so itself)
  if (game_pictures::DecodePng(png, out, &error)) return true;
  std::lock_guard lock(g_mutex);
  if (g_unreadable.insert(mods::Describe(file)).second) REXLOG_WARN("Mods: {} {}", mods::Describe(file), error);
  return false;
}

// The id of the texture / sprite `name` as the disc has it ("-" = the port's own).
std::string DiscId(const Bytes& disc, const std::vector<Chunk>& top, uint32_t kind, std::string_view name) {
  for (const Chunk& c : top) {
    if (c.id != kind || pure3d::NameOf(disc, c) != name) continue;
    const Node n = pure3d::ToNode(disc, c);
    return n.children.empty() ? "-" : PictureId(game_pictures::FileOf(n.children[0]));
  }
  return "-";
}

// The offer for a texture: the last mod's that fits it. `disc_id` is asked only
// if one of them names an id.
const Offer* OfferFor(std::string_view name, const std::function<const std::string&()>& disc_id) {
  const std::string whole = mods::Lower(name);
  const Offer* best = nullptr;
  // "crate.png" for "crate.tga"; "crate.tga.png" is understood too, and picks
  // one where the disc has a crate.tga AND a crate.bmp.
  for (const std::string& key : {game_pictures::WithoutExtension(whole), whole}) {
    const auto it = g_offers.find(key);
    if (it == g_offers.end()) continue;
    for (const Offer& o : it->second) {
      if (!o.id.empty() && o.id != disc_id()) continue;
      // Later mods win; in one mod, the one with an id does.
      if (!best || o.file.mod > best->file.mod || (o.file.mod == best->file.mod && !o.id.empty())) best = &o;
    }
  }
  return best;
}

// Every .p3d file of the game, after the port's own patches (data_patcher.h).
bool Patch(const std::string& file_name, const Bytes& disc, const Bytes& original, Bytes* patched) {
  const auto start = std::chrono::steady_clock::now();
  Chunk root;
  std::vector<Chunk> top;
  if (!pure3d::Parse(original, &root, &top)) return false;  // (sound data is big-endian: no pictures there)
  Chunk disc_root;
  std::vector<Chunk> disc_top;
  pure3d::Parse(disc, &disc_root, &disc_top);
  std::unordered_map<size_t, Bytes> changed;  // index in `top` -> the new chunk
  for (size_t i = 0; i < top.size(); ++i) {
    const Chunk& c = top[i];
    if (c.id != game_pictures::kChunkTexture && c.id != pure3d::kChunkSprite) continue;
    const std::string name(pure3d::NameOf(original, c));
    std::string id;
    const auto disc_id = [&]() -> const std::string& {
      if (id.empty()) id = DiscId(disc, disc_top, c.id, name);
      return id;
    };
    const Offer* offer = OfferFor(name, disc_id);
    if (!offer) continue;
    Picture picture;
    if (!Decode(offer->file, &picture)) continue;
    Node n = pure3d::ToNode(original, c);
    if (!game_pictures::Replace(&n, picture)) {
      REXLOG_WARN("Mods: {} in {} is built in a way that can't be replaced yet", name, file_name);
      continue;
    }
    changed[i] = pure3d::ToBytes(n);
    bool first;
    {
      std::lock_guard lock(g_mutex);
      first = g_used.insert(mods::Describe(offer->file)).second;
    }
    if (first || REXCVAR_GET(debug_mod_textures)) {
      REXLOG_INFO("Mods: {} -> {} in {} (picture id {})", mods::Describe(offer->file), name, file_name, disc_id());
    }
  }
  if (changed.empty()) return false;
  Bytes children;
  children.reserve(original.size());
  for (size_t i = 0; i < top.size(); ++i) {
    const auto it = changed.find(i);
    if (it != changed.end()) {
      children.insert(children.end(), it->second.begin(), it->second.end());
    } else {
      children.insert(children.end(), original.begin() + ptrdiff_t(top[i].offset),
                      original.begin() + ptrdiff_t(top[i].offset + top[i].total_size));
    }
  }
  *patched = pure3d::WithChildren(original, root, children);
  const double ms = std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - start).count();
  REXLOG_INFO("Mods: {} texture(s) replaced in {} in {:.0f} ms", changed.size(), file_name, ms);
  return true;
}

}  // namespace

void Register() {
  size_t count = 0;
  for (const mods::File& f : mods::FindIn("textures/")) {
    if (!f.name.ends_with(".png")) {
      REXLOG_WARN("Mods: {} isn't a .png: not used", mods::Describe(f));
      continue;
    }
    std::string key, id;
    game_pictures::ParseFileName(f.name, &key, &id);
    g_offers[key].push_back({f, std::move(id)});
    ++count;
  }
  if (!model_mods::Register()) {
    if (count) data_patcher::SetLastPatch("mods' textures", &Patch);
    return;
  }
  // The models first: a texture of the mod's own then wins over a model's picture.
  data_patcher::SetLastPatch("mods", [](const std::string& name, const Bytes& disc, const Bytes& original, Bytes* patched) {
    const bool models = model_mods::Patch(name, original, patched);
    Bytes textured;
    if (!Patch(name, disc, models ? *patched : original, &textured)) return models;
    *patched = std::move(textured);
    return true;
  });
}

}  // namespace texture_mods
