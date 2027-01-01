// =============================================================================
// mods/zip_reader.cpp -- see zip_reader.h
// =============================================================================
#include "zip_reader.h"

#include <algorithm>
#include <array>
#include <fstream>

// stb_image (from the SDK's source tree), private to this file: only its
// "inflate" is used here, the unpacker its PNG reader has inside.
#define STB_IMAGE_STATIC
#define STB_IMAGE_IMPLEMENTATION
#define STBI_ONLY_PNG
#include "stb_image.h"

namespace mods {
namespace {

// .zip numbers are little-endian.
uint16_t Le16(const uint8_t* p) { return uint16_t(p[0] | p[1] << 8); }
uint32_t Le32(const uint8_t* p) { return uint32_t(Le16(p)) | uint32_t(Le16(p + 2)) << 16; }

// The checksum .zip (and PNG) use.
uint32_t Crc32(const std::vector<uint8_t>& data) {
  static const std::array<uint32_t, 256> table = [] {
    std::array<uint32_t, 256> t{};
    for (uint32_t i = 0; i < 256; ++i) {
      uint32_t c = i;
      for (int k = 0; k < 8; ++k) c = c & 1 ? 0xEDB88320u ^ (c >> 1) : c >> 1;
      t[i] = c;
    }
    return t;
  }();
  uint32_t c = ~0u;
  for (const uint8_t b : data) c = table[(c ^ b) & 0xFF] ^ (c >> 8);
  return ~c;
}

bool ReadAt(std::ifstream& in, uint64_t at, size_t size, std::vector<uint8_t>* out) {
  out->resize(size);
  in.clear();
  in.seekg(std::streamoff(at));
  return size == 0 || bool(in.read(reinterpret_cast<char*>(out->data()), std::streamsize(size)));
}

}  // namespace

bool ListZip(const std::filesystem::path& zip, std::vector<ZipEntry>* out, std::string* error) {
  std::ifstream in(zip, std::ios::binary | std::ios::ate);
  if (!in) {
    *error = "can't be opened";
    return false;
  }
  const uint64_t file_size = uint64_t(in.tellg());
  // The end record: 22 bytes + a comment of up to 65,535, searched from the end.
  const size_t tail_size = size_t(std::min<uint64_t>(file_size, 22 + 65535));
  std::vector<uint8_t> tail;
  if (tail_size < 22 || !ReadAt(in, file_size - tail_size, tail_size, &tail)) {
    *error = "isn't a .zip file";
    return false;
  }
  size_t end = tail_size - 22;
  while (Le32(&tail[end]) != 0x06054B50) {
    if (end-- == 0) {
      *error = "isn't a complete .zip file";
      return false;
    }
  }
  const uint32_t count = Le16(&tail[end + 10]);
  const uint32_t size = Le32(&tail[end + 12]);
  const uint32_t at = Le32(&tail[end + 16]);
  std::vector<uint8_t> d;
  if (uint64_t(at) + size > file_size || !ReadAt(in, at, size, &d)) {
    *error = "has a damaged file list (or is over 4 GB)";
    return false;
  }
  size_t p = 0;
  for (uint32_t i = 0; i < count; ++i) {
    if (p + 46 > d.size() || Le32(&d[p]) != 0x02014B50) {
      *error = "has a damaged file list";
      return false;
    }
    const uint16_t flags = Le16(&d[p + 8]);
    const size_t name_size = Le16(&d[p + 28]);
    const size_t next = p + 46 + name_size + Le16(&d[p + 30]) + Le16(&d[p + 32]);
    if (next > d.size()) {
      *error = "has a damaged file list";
      return false;
    }
    ZipEntry e;
    e.method = Le16(&d[p + 10]);
    e.crc = Le32(&d[p + 16]);
    e.packed_size = Le32(&d[p + 20]);
    e.size = Le32(&d[p + 24]);
    e.header_at = Le32(&d[p + 42]);
    e.name.assign(reinterpret_cast<const char*>(&d[p + 46]), name_size);
    std::replace(e.name.begin(), e.name.end(), '\\', '/');  // some old Windows programs
    p = next;
    if (e.name.empty() || e.name.back() == '/') continue;  // a folder
    if (flags & 1) {
      *error = "needs a password";
      return false;
    }
    out->push_back(std::move(e));
  }
  return true;
}

bool ReadZipEntry(const std::filesystem::path& zip, const ZipEntry& e, std::vector<uint8_t>* out,
                  std::string* error) {
  if (e.size > kLargestZipFile || e.packed_size > kLargestZipFile) {
    *error = "is too big";
    return false;
  }
  std::ifstream in(zip, std::ios::binary);
  std::vector<uint8_t> head, packed;
  // The local header repeats the name; its "extra" part can have another
  // length than the file list's, so both lengths are read here.
  if (!in || !ReadAt(in, e.header_at, 30, &head) || Le32(&head[0]) != 0x04034B50 ||
      !ReadAt(in, uint64_t(e.header_at) + 30 + Le16(&head[26]) + Le16(&head[28]), e.packed_size, &packed)) {
    *error = "can't be read out of the .zip";
    return false;
  }
  if (e.method == 0) {
    *out = std::move(packed);
  } else if (e.method == 8) {
    out->resize(e.size);
    // (An empty file has nothing to unpack into.)
    if (e.size && stbi_zlib_decode_noheader_buffer(reinterpret_cast<char*>(out->data()), int(e.size),
                                                   reinterpret_cast<const char*>(packed.data()),
                                                   int(packed.size())) != int(e.size)) {
      *error = "is damaged in the .zip";
      return false;
    }
  } else {
    *error = "is packed in a way that isn't supported (use an ordinary .zip)";
    return false;
  }
  if (out->size() != e.size || Crc32(*out) != e.crc) {
    *error = "is damaged in the .zip";
    return false;
  }
  return true;
}

}  // namespace mods
