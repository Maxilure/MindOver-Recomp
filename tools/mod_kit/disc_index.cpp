// =============================================================================
// tools/mod_kit/disc_index.cpp -- see disc_index.h
// =============================================================================
#include "disc_index.h"

#include <algorithm>
#include <chrono>
#include <fstream>
#include <set>
#include <sstream>

#include "data/pure3d.h"
#include "data/rcf_archive.h"
#include "mod_project.h"

namespace mod_kit {
namespace {

using pure3d::Bytes;
using pure3d::Chunk;

constexpr uint32_t kChunkBank = 0x1800D;
constexpr uint32_t kChunkBankLanguage = 0x1800E;
constexpr const char* kCacheVersion = "mod kit disc index 1";

// One field of the cache file: no TABs or line ends in it.
std::string Escaped(const std::string& s) {
  std::string out;
  for (const char c : s) {
    if (c == '\\') out += "\\\\";
    else if (c == '\n') out += "\\n";
    else if (c == '\r') out += "\\r";
    else if (c == '\t') out += "\\t";
    else out += c;
  }
  return out;
}
std::string Unescaped(const std::string& s) {
  std::string out;
  for (size_t i = 0; i < s.size(); ++i) {
    if (s[i] != '\\' || i + 1 == s.size()) out += s[i];
    else {
      const char e = s[++i];
      out += e == 'n' ? '\n' : e == 'r' ? '\r' : e == 't' ? '\t' : e;
    }
  }
  return out;
}

bool OtherConsole(const std::string& text) {
  const std::string t = Lower(text);
  return t.find("wii") != std::string::npos || t.find("nunchu") != std::string::npos;
}

// The banks in `chunks` and one level further down (as the game's patch looks).
void FindTexts(const Bytes& d, const std::vector<Chunk>& chunks, int depth, DiscTexts* out) {
  for (const Chunk& c : chunks) {
    if (c.id != kChunkBank) {
      if (depth > 0) FindTexts(d, pure3d::ChildrenOf(d, c), depth - 1, out);
      continue;
    }
    const std::string bank(pure3d::NameOf(d, c));
    for (const Chunk& l : pure3d::ChildrenOf(d, c)) {
      if (l.id != kChunkBankLanguage || l.data_size < 13) continue;
      // name, letter, count / modulus / bytes, keys, offsets, UTF-16 strings
      size_t p = l.offset + 13 + d[l.offset + 12];
      const size_t end = l.offset + l.total_size;
      if (p + 13 > end) continue;
      const char letter = char(d[p]);
      const uint64_t count = pure3d::Le32(&d[p + 1]);
      const size_t keys = p + 13, offsets = keys + size_t(count) * 4, area = offsets + size_t(count) * 4;
      if (count > 100000 || area > end) continue;
      for (uint32_t i = 0; i < count; ++i) {
        std::u16string text;
        for (size_t q = area + pure3d::Le32(&d[offsets + 4 * i]); q + 1 < end && (d[q] | d[q + 1]); q += 2) {
          text += char16_t(d[q] | d[q + 1] << 8);
        }
        std::string utf8 = ToUtf8(text);
        std::string& have = out->strings[{bank, pure3d::Le32(&d[keys + 4 * i])}][letter];
        if (have.empty() || (OtherConsole(have) && !OtherConsole(utf8))) have = std::move(utf8);
      }
    }
  }
}

}  // namespace

std::string ToUtf8(std::u16string_view text) {
  std::string out;
  for (size_t i = 0; i < text.size(); ++i) {
    uint32_t c = text[i];
    if (c >= 0xD800 && c < 0xDC00 && i + 1 < text.size()) c = 0x10000 + ((c - 0xD800) << 10) + (text[++i] - 0xDC00);
    if (c < 0x80) out += char(c);
    else if (c < 0x800) (out += char(0xC0 | c >> 6)) += char(0x80 | (c & 63));
    else if (c < 0x10000) ((out += char(0xE0 | c >> 12)) += char(0x80 | (c >> 6 & 63))) += char(0x80 | (c & 63));
    else (((out += char(0xF0 | c >> 18)) += char(0x80 | (c >> 12 & 63))) += char(0x80 | (c >> 6 & 63))) += char(0x80 | (c & 63));
  }
  return out;
}
std::u16string ToUtf16(std::string_view s) {
  std::u16string out;
  for (size_t i = 0; i < s.size();) {
    const uint8_t b = uint8_t(s[i]);
    const int more = b < 0x80 ? 0 : b >= 0xF0 ? 3 : b >= 0xE0 ? 2 : b >= 0xC0 ? 1 : 0;
    uint32_t c = more == 0 ? b : b & (0x3F >> more);
    for (int k = 1; k <= more && i + k < s.size(); ++k) c = c << 6 | (uint8_t(s[i + k]) & 63);
    i += size_t(more) + 1;
    if (c >= 0x10000) {
      out += char16_t(0xD800 + ((c - 0x10000) >> 10));
      out += char16_t(0xDC00 + ((c - 0x10000) & 0x3FF));
    } else {
      out += char16_t(c);
    }
  }
  return out;
}

std::string DiscTexture::FileName() const {
  const std::string stem_as_written = game_pictures::WithoutExtension(name);
  return stem_as_written + (shared_name ? "@" + id : "") + ".png";
}

DiscIndex::~DiscIndex() {
  stop_ = true;
  if (thread_.joinable()) thread_.join();
}

void DiscIndex::Start(const std::filesystem::path& game_folder) {
  archive_ = game_folder / "game" / "default.rcf";
  cache_ = game_folder / "cache" / "mod_kit" / "disc.txt";
  std::error_code ec;
  stamp_ = std::to_string(std::filesystem::file_size(archive_, ec)) + " " +
           std::to_string(std::filesystem::last_write_time(archive_, ec).time_since_epoch().count());
  thread_ = std::thread([this] { Run(); });
}

void DiscIndex::Run() {
  if (!ReadCache()) {
    textures_.clear();
    texts_ = {};
    struct File { std::string name; uint32_t at, size; };
    std::vector<File> files;
    std::ifstream in(archive_, std::ios::binary);
    if (!rcf_archive::Walk(in, archive_, &error_, [&](std::string_view name, uint32_t at, uint32_t size) {
          if (name.ends_with(".p3d")) files.push_back({std::string(name), at, size});
          return stop_.load();
        })) {
      ready_ = true;
      return;
    }
    uint64_t total = 1, done = 0;
    for (const File& f : files) total += f.size;
    std::map<std::string, int> known;  // kind + name + id -> index
    Bytes d;
    for (const File& f : files) {
      if (stop_) return;
      d.resize(f.size);
      in.clear();
      in.seekg(f.at);
      if (!in.read(reinterpret_cast<char*>(d.data()), f.size)) {
        error_ = "can't read " + f.name + " out of default.rcf";
        break;
      }
      done += f.size;
      progress_ = float(double(done) / double(total));
      Chunk root;
      std::vector<Chunk> top;
      if (!pure3d::Parse(d, &root, &top)) continue;
      FindTexts(d, top, 1, &texts_);
      std::string package = f.name;
      std::replace(package.begin(), package.end(), '\\', '/');
      for (const Chunk& c : top) {
        if (c.id != game_pictures::kChunkTexture && c.id != pure3d::kChunkSprite) continue;
        const pure3d::Node n = pure3d::ToNode(d, c);
        game_pictures::Info info;
        if (!game_pictures::Describe(n, &info)) continue;
        const std::string id = game_pictures::PictureId(game_pictures::FileOf(n.children[0]));
        const auto [it, fresh] = known.emplace((info.sprite ? "s" : "t") + Lower(info.name) + "\n" + id,
                                               int(textures_.size()));
        if (fresh) {
          DiscTexture t;
          t.name = info.name;
          t.id = id;
          t.sprite = info.sprite;
          t.alpha = info.alpha;
          t.few_colours = info.few_colours;
          t.width = info.width;
          t.height = info.height;
          t.at = f.at + uint32_t(c.offset);
          t.size = c.total_size;
          textures_.push_back(std::move(t));
        }
        auto& packages = textures_[size_t(it->second)].packages;
        if (packages.empty() || packages.back() != package) packages.push_back(package);
      }
    }
    if (error_.empty()) WriteCache();
  }
  Finish();
  progress_ = 1;
  ready_ = true;
}

void DiscIndex::Finish() {
  std::sort(textures_.begin(), textures_.end(), [](const DiscTexture& a, const DiscTexture& b) {
    const std::string x = Lower(a.name), y = Lower(b.name);
    return x != y ? x < y : a.id < b.id;
  });
  std::map<std::string, std::set<std::string>> ids;
  for (DiscTexture& t : textures_) {
    t.stem = Lower(game_pictures::WithoutExtension(t.name));
    ids[t.stem].insert(t.id);
  }
  for (size_t i = 0; i < textures_.size(); ++i) {
    DiscTexture& t = textures_[i];
    t.shared_name = ids[t.stem].size() > 1;
    by_name_.emplace(t.stem, int(i));
    if (const std::string whole = Lower(t.name); whole != t.stem) by_name_.emplace(whole, int(i));
  }
}

std::vector<int> DiscIndex::Match(const std::string& file_name) const {
  std::string key, id;
  game_pictures::ParseFileName(file_name, &key, &id);
  std::vector<int> out;
  const auto [from, to] = by_name_.equal_range(key);
  for (auto it = from; it != to; ++it) {
    if (id.empty() || textures_[size_t(it->second)].id == id) out.push_back(it->second);
  }
  return out;
}

bool DiscIndex::Load(const DiscTexture& t, game_pictures::Picture* out) const {
  std::ifstream in(archive_, std::ios::binary);
  Bytes d(t.size);
  in.seekg(t.at);
  if (!in.read(reinterpret_cast<char*>(d.data()), t.size)) return false;
  const std::vector<Chunk> chunks = pure3d::Children(d, 0, d.size());
  return chunks.size() == 1 && game_pictures::Read(pure3d::ToNode(d, chunks[0]), out);
}

// The cache: a heading, then "T" lines (textures) and "S" lines (strings).
bool DiscIndex::ReadCache() {
  std::ifstream in(cache_, std::ios::binary);
  std::string line;
  if (!in || !std::getline(in, line) || line != std::string(kCacheVersion) + " " + stamp_) return false;
  bool whole = false;
  while (std::getline(in, line)) {
    std::vector<std::string> f;
    std::istringstream fields(line);
    for (std::string one; std::getline(fields, one, '\t');) f.push_back(Unescaped(one));
    if (f.size() == 10 && f[0] == "T") {
      DiscTexture t;
      t.name = f[1];
      t.id = f[2];
      t.sprite = f[3].find('s') != std::string::npos;
      t.alpha = f[3].find('a') != std::string::npos;
      t.few_colours = f[3].find('p') != std::string::npos;
      t.width = uint32_t(std::strtoul(f[4].c_str(), nullptr, 10));
      t.height = uint32_t(std::strtoul(f[5].c_str(), nullptr, 10));
      t.at = uint32_t(std::strtoul(f[6].c_str(), nullptr, 10));
      t.size = uint32_t(std::strtoul(f[7].c_str(), nullptr, 10));
      std::istringstream packages(f[8]);
      for (std::string p; packages >> p;) t.packages.push_back(p);
      textures_.push_back(std::move(t));
    } else if (f.size() >= 4 && f[0] == "S") {
      texts_.strings[{f[1], uint32_t(std::strtoul(f[2].c_str(), nullptr, 10))}][f[3][0]] = f.size() > 4 ? f[4] : "";
    } else if (f.size() == 1 && f[0] == "END") {
      whole = true;
    }
  }
  return whole;
}

void DiscIndex::WriteCache() const {
  std::ostringstream out;
  out << kCacheVersion << " " << stamp_ << "\n";
  for (const DiscTexture& t : textures_) {
    out << "T\t" << Escaped(t.name) << "\t" << t.id << "\t-" << (t.sprite ? "s" : "") << (t.alpha ? "a" : "")
        << (t.few_colours ? "p" : "") << "\t" << t.width << "\t" << t.height << "\t" << t.at << "\t" << t.size << "\t";
    for (const std::string& p : t.packages) out << p << " ";
    out << "\t.\n";
  }
  for (const auto& [key, languages] : texts_.strings) {
    for (const auto& [letter, text] : languages) {
      out << "S\t" << key.first << "\t" << key.second << "\t" << letter << "\t" << Escaped(text) << "\n";
    }
  }
  out << "END\n";
  const std::string text = out.str();
  std::string error;  // (without the cache the next start only takes longer)
  WriteFile(cache_, text.data(), text.size(), &error);
}

}  // namespace mod_kit
