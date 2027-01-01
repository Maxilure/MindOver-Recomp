// =============================================================================
// mods/zip_reader.h -- reads the files inside a .zip (a mod shared as one file)
// =============================================================================
//
// A mod can be a folder or a .zip of that folder (mods.h). Nothing is ever
// unpacked to disk: a file inside the .zip is read into memory when it's
// wanted, so a .zip can't write anywhere, whatever names it holds.
//
// THE FORMAT, as far as it's needed: the END RECORD (last ~64 KB of the file,
// "PK\5\6") says where the CENTRAL DIRECTORY is: one entry per file with its
// name, sizes, checksum, compression method and the place of its LOCAL HEADER,
// which the file's bytes follow. Methods read: 0 (stored) and 8 (deflate, what
// every zip program writes). Not read: passwords, zip64 (over 4 GB).
// =============================================================================
#pragma once

#include <cstdint>
#include <filesystem>
#include <string>
#include <vector>

namespace mods {

struct ZipEntry {
  std::string name;  // as in the .zip, "/" between folders
  uint32_t packed_size = 0, size = 0, crc = 0;
  uint32_t header_at = 0;  // the local header's place in the file
  uint16_t method = 0;
};

// The largest file read out of a .zip: a damaged or hostile one can claim any size.
constexpr uint32_t kLargestZipFile = 256u << 20;

// The files (not the folders) in `zip`; false + `error` if it can't be read.
bool ListZip(const std::filesystem::path& zip, std::vector<ZipEntry>* out, std::string* error);

// One of them, unpacked and its checksum compared.
bool ReadZipEntry(const std::filesystem::path& zip, const ZipEntry& entry, std::vector<uint8_t>* out,
                  std::string* error);

}  // namespace mods
