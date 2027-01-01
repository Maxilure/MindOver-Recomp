// =============================================================================
// tools/mod_kit/export.h -- a mod into one .zip to share (mod_project.h)
// =============================================================================
#pragma once

#include <filesystem>
#include <string>
#include <vector>

#include "disc_index.h"
#include "mod_project.h"

namespace mod_kit {

struct ExportReport {
  std::filesystem::path zip;
  int textures = 0, subtitles = 0, texts = 0, others = 0;
  std::vector<std::string> left_out;  // "textures/x.png: the same as the original"
  std::vector<std::string> hints;     // nothing wrong, but worth a look
};
// False + `error` = no .zip was made.
bool ExportMod(const ModProject& mod, const DiscIndex& disc, ExportReport* report, std::string* error);

}  // namespace mod_kit
