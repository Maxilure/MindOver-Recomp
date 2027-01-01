// =============================================================================
// data/rcf_archive.cpp -- see rcf_archive.h
// =============================================================================
#include "rcf_archive.h"

#include <algorithm>
#include <cstring>
#include <utility>

namespace rcf_archive {
namespace {

uint32_t Be32(const uint8_t* p) {
  return uint32_t(p[0]) << 24 | uint32_t(p[1]) << 16 | uint32_t(p[2]) << 8 | p[3];
}
uint32_t Le32(const uint8_t* p) {
  return uint32_t(p[3]) << 24 | uint32_t(p[2]) << 16 | uint32_t(p[1]) << 8 | p[0];
}

}  // namespace

bool Walk(std::ifstream& in, const std::filesystem::path& archive, std::string* error,
                 const std::function<bool(std::string_view, uint32_t, uint32_t)>& visit) {
  uint8_t header[0x3C];
  if (!in.read(reinterpret_cast<char*>(header), sizeof(header)) ||
      std::memcmp(header, "ATG CORE CEMENT LIBRARY", 23) != 0) {
    *error = archive.string() + " isn't a readable RCF archive";
    return false;
  }
  const uint32_t directory_offset = Be32(header + 0x24);
  const uint32_t names_offset = Be32(header + 0x2C);
  const uint32_t names_size = Be32(header + 0x30);
  const uint32_t count = Be32(header + 0x38);
  Bytes directory(size_t(count) * 12);
  in.seekg(directory_offset);
  if (!in.read(reinterpret_cast<char*>(directory.data()), directory.size())) {
    *error = "can't read the archive's directory";
    return false;
  }
  std::vector<std::pair<uint32_t, uint32_t>> files(count);  // (offset, size)
  for (uint32_t i = 0; i < count; ++i) {
    files[i] = {Be32(&directory[size_t(i) * 12 + 4]), Be32(&directory[size_t(i) * 12 + 8])};
  }
  std::sort(files.begin(), files.end());
  Bytes names(names_size);
  in.seekg(names_offset);
  if (!in.read(reinterpret_cast<char*>(names.data()), names.size())) {
    *error = "can't read the archive's names";
    return false;
  }
  size_t p = 8;
  for (uint32_t i = 0; i < count && p + 16 <= names.size(); ++i) {
    p += 12;
    const uint32_t length = Le32(&names[p]);
    p += 4;
    if (length == 0 || p + length > names.size()) {
      break;
    }
    const std::string_view name(reinterpret_cast<const char*>(&names[p]), length - 1);
    p += length + 3;
    if (visit(name, files[i].first, files[i].second)) return true;
  }
  return true;
}

bool ReadFile(const std::filesystem::path& archive, std::string_view wanted, Bytes* out,
                     std::string* error) {
  std::ifstream in(archive, std::ios::binary);
  bool found = false, failed = false;
  if (!Walk(in, archive, error, [&](std::string_view name, uint32_t offset, uint32_t size) {
        if (name != wanted) return false;
        found = true;
        out->resize(size);
        in.seekg(offset);
        if (!in.read(reinterpret_cast<char*>(out->data()), out->size())) {
          *error = "can't read " + std::string(wanted);
          failed = true;
        }
        return true;
      })) {
    return false;
  }
  if (failed) return false;
  if (!found) *error = std::string(wanted) + " isn't in " + archive.filename().string();
  return found;
}

}  // namespace rcf_archive
