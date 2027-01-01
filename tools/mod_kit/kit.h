// =============================================================================
// tools/mod_kit/kit.h -- what the kit's pages share
// =============================================================================
#pragma once

#include <SDL3/SDL.h>

#include <filesystem>
#include <optional>
#include <string>

#include "disc_index.h"
#include "mod_project.h"

namespace mod_kit {

struct Kit {
  std::filesystem::path root;  // the game folder (it has game/default.rcf)
  SDL_Window* window = nullptr;
  SDL_Renderer* renderer = nullptr;
  DiscIndex disc;
  std::optional<ModProject> mod;  // none = the port's own subtitles

  // The bottom line: the last thing done, or what went wrong.
  std::string status;
  bool status_bad = false;
  uint64_t status_at = 0;
  void Say(std::string text, bool bad = false) {
    status = std::move(text);
    status_bad = bad;
    status_at = SDL_GetTicks();
  }
};

// The colours that mean something (the rest: main.cpp's style).
constexpr uint32_t kOrange = 0xFF228CF5;  // ImU32: 0xAABBGGRR
constexpr uint32_t kGood = 0xFF7BD08B;
constexpr uint32_t kWarn = 0xFF5CC2F2;

}  // namespace mod_kit
