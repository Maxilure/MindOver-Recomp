// =============================================================================
// tools/mod_kit/picture_loader.h -- pictures for the window, loaded beside it
// =============================================================================
//
// The Textures page shows hundreds of pictures; each has to be read, decoded
// and shrunk. A thread does that; the page asks every frame for what is in
// view and gets it when it's there. The least recently seen ones go again.
// =============================================================================
#pragma once

#include <SDL3/SDL.h>

#include <condition_variable>
#include <cstdint>
#include <functional>
#include <map>
#include <mutex>
#include <string>
#include <thread>

#include "mods/game_pictures.h"

namespace mod_kit {

class PictureLoader {
 public:
  explicit PictureLoader(SDL_Renderer* renderer);
  ~PictureLoader();

  struct Shown {
    SDL_Texture* texture = nullptr;  // null = it couldn't be read
    uint32_t width = 0, height = 0;  // the picture's own size
  };
  using Source = std::function<bool(game_pictures::Picture*)>;
  // The picture `key`, at most `side` pixels; null while it's being loaded.
  // `source` reads it (on the loader's thread).
  const Shown* Get(const std::string& key, uint32_t side, const Source& source);
  // Once a frame: finished ones become textures, old ones go.
  void Update();
  bool busy();

 private:
  void Run();
  struct Entry {
    Source source;
    uint32_t side = 0;
    enum { kWaiting, kWorking, kDone, kReady } state = kWaiting;
    uint64_t seen = 0;  // the frame it was last asked for
    game_pictures::Picture picture;
    Shown shown;
  };
  SDL_Renderer* renderer_;
  std::mutex mutex_;
  std::condition_variable wake_;
  std::map<std::string, Entry> entries_;
  uint64_t frame_ = 1;
  bool stop_ = false;
  std::thread thread_;
};

}  // namespace mod_kit
