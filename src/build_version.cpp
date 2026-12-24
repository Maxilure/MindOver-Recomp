// =============================================================================
// build_version.cpp -- see build_version.h
// =============================================================================
#include "build_version.h"

// Written into the build folder by cmake/build_version.cmake. The ONLY
// include of it: every other file asks the functions below.
#include "build_version_values.h"

namespace build_version {
namespace {
constexpr const char* kMark = "-exp-";
}  // namespace

const char* Version() { return MOR_BUILD_VERSION; }
const char* Commit() { return MOR_BUILD_COMMIT; }

bool Experimental() {
  static const bool yes = std::string(Version()).find(kMark) != std::string::npos;
  return yes;
}

std::string Label() {
  std::string label = Version();
  if (MOR_BUILD_LOCAL) {
    if (MOR_BUILD_NEXT_EXP > 0) label += kMark + std::to_string(MOR_BUILD_NEXT_EXP);
    label += " (local build)";
  }
  return label;
}

const char* OnlineVersion() {
  static const std::string version = [] {
    std::string v = Version();
    const size_t at = v.find(kMark);
    if (at == std::string::npos || MOR_BUILD_GAME == 0) return v;
    return v.substr(0, at + std::string(kMark).size()) + std::to_string(MOR_BUILD_GAME);
  }();
  return version.c_str();
}

}  // namespace build_version
