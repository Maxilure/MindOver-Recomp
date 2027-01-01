// =============================================================================
// data/rcf_archive.h -- reading the disc's .rcf archives
// =============================================================================
//
// RCF 2.1 ("ATG CORE CEMENT LIBRARY", big-endian; more in audio_trace.cpp): a
// directory (hash, offset, size; sorted by hash) gives each file its place, a
// names table lists the files in the order of their data. Used by the game's
// data patches (data_patcher.h) and the Mod Kit (tools/mod_kit): no SDK here.
// =============================================================================
#pragma once

#include <cstdint>
#include <filesystem>
#include <fstream>
#include <functional>
#include <string>
#include <string_view>
#include <vector>

namespace rcf_archive {

using Bytes = std::vector<uint8_t>;

// `visit(name, offset, size)` for every file, in data order; it returns true
// to stop. False + `error` if `archive` (opened as `in`) can't be read.
bool Walk(std::ifstream& in, const std::filesystem::path& archive, std::string* error,
          const std::function<bool(std::string_view, uint32_t, uint32_t)>& visit);

// One file, by the name the archive lists it under ("package\\cdd70a8c.p3d").
bool ReadFile(const std::filesystem::path& archive, std::string_view wanted, Bytes* out, std::string* error);

}  // namespace rcf_archive
