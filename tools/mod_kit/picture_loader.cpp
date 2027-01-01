// =============================================================================
// tools/mod_kit/picture_loader.cpp -- see picture_loader.h
// =============================================================================
#include "picture_loader.h"

#include <algorithm>

namespace mod_kit {

constexpr size_t kMostKept = 900;

PictureLoader::PictureLoader(SDL_Renderer* renderer) : renderer_(renderer), thread_([this] { Run(); }) {}

PictureLoader::~PictureLoader() {
  {
    std::lock_guard lock(mutex_);
    stop_ = true;
  }
  wake_.notify_all();
  thread_.join();
  for (auto& [key, e] : entries_) {
    if (e.shown.texture) SDL_DestroyTexture(e.shown.texture);
  }
}

const PictureLoader::Shown* PictureLoader::Get(const std::string& key, uint32_t side, const Source& source) {
  std::lock_guard lock(mutex_);
  Entry& e = entries_[key];
  if (!e.source) {
    e.source = source;
    e.side = side;
    wake_.notify_one();
  }
  e.seen = frame_;
  return e.state == Entry::kReady ? &e.shown : nullptr;
}

void PictureLoader::Run() {
  std::unique_lock lock(mutex_);
  while (!stop_) {
    // What was asked for last comes first: that's what is in view now.
    Entry* next = nullptr;
    for (auto& [key, e] : entries_) {
      if (e.state == Entry::kWaiting && (!next || e.seen > next->seen)) next = &e;
    }
    if (!next) {
      wake_.wait(lock);
      continue;
    }
    next->state = Entry::kWorking;  // (entries being worked on are never removed)
    const Source source = next->source;
    const uint32_t side = next->side;
    lock.unlock();
    game_pictures::Picture p;
    Shown shown;
    if (source(&p) && p.width && p.height) {
      shown.width = p.width;
      shown.height = p.height;
      if (const uint32_t longest = std::max(p.width, p.height); longest > side) {
        p = game_pictures::Resized(p, std::max(1u, p.width * side / longest), std::max(1u, p.height * side / longest));
      }
    } else {
      p = {};
    }
    lock.lock();
    next->picture = std::move(p);
    next->shown = shown;
    next->state = Entry::kDone;
  }
}

void PictureLoader::Update() {
  std::lock_guard lock(mutex_);
  ++frame_;
  for (auto& [key, e] : entries_) {
    if (e.state != Entry::kDone) continue;
    if (!e.picture.rgba.empty()) {
      const int w = int(e.picture.width), h = int(e.picture.height);
      e.shown.texture = SDL_CreateTexture(renderer_, SDL_PIXELFORMAT_RGBA32, SDL_TEXTUREACCESS_STATIC, w, h);
      if (e.shown.texture) {
        SDL_UpdateTexture(e.shown.texture, nullptr, e.picture.rgba.data(), w * 4);
        SDL_SetTextureBlendMode(e.shown.texture, SDL_BLENDMODE_BLEND);
      }
    }
    e.picture = {};
    e.state = Entry::kReady;
  }
  // Requests scrolled past before their turn, and the oldest pictures.
  std::erase_if(entries_, [&](auto& one) { return one.second.state == Entry::kWaiting && one.second.seen + 30 < frame_; });
  while (entries_.size() > kMostKept) {
    auto oldest = entries_.end();
    for (auto it = entries_.begin(); it != entries_.end(); ++it) {
      if (it->second.state == Entry::kReady && it->second.seen + 5 < frame_ &&
          (oldest == entries_.end() || it->second.seen < oldest->second.seen)) {
        oldest = it;
      }
    }
    if (oldest == entries_.end()) break;
    if (oldest->second.shown.texture) SDL_DestroyTexture(oldest->second.shown.texture);
    entries_.erase(oldest);
  }
}

bool PictureLoader::busy() {
  std::lock_guard lock(mutex_);
  return std::any_of(entries_.begin(), entries_.end(), [](const auto& one) { return one.second.state != Entry::kReady; });
}

}  // namespace mod_kit
