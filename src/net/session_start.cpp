// =============================================================================
// net/session_start.cpp -- the host starts the game: its save goes to every guest
// (see session_start.h for the plan and the wire format)
// =============================================================================

#include "session_sync.h"
#include "session_start.h"

#include <algorithm>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <iterator>
#include <mutex>
#include <vector>

#include <fmt/format.h>
#include <rex/logging.h>

#include "../players/more_players.h"
#include "../data/fight_tree.h"
#include "../saves/quick_load.h"
#include "../saves/save_library.h"
#include "../saves/save_files.h"
#include "state_sync.h"

namespace net {
// state_sync.cpp's senders (declared there, as session_sync.cpp does).
void BroadcastFromHost(const uint8_t* data, size_t size, bool reliable);
}  // namespace net

namespace net::session_start {
namespace {

constexpr size_t kHeader = 13;      // see the wire layout in the header
constexpr size_t kChunk = 1000;     // bytes of the file per packet (well under a UDP datagram)
constexpr size_t kMinFile = 4 + 20174;      // the size word + the game's block (save_files.h)
constexpr size_t kMaxFile = 256 * 1024;     // far more than any save: a sanity limit

std::mutex g_mutex;
uint16_t g_sent = 0;               // host: the last start number sent
uint16_t g_receiving = 0;          // guest: the start being received (0 = none)
std::vector<uint8_t> g_file;       // guest: its bytes so far
size_t g_have = 0;                 // guest: bytes received in order
std::string g_last;                // the last thing that happened (console status)

void SetLast(std::string text) {
  std::lock_guard lock(g_mutex);
  g_last = std::move(text);
}

void PutLE16(uint8_t* p, uint16_t v) { p[0] = uint8_t(v); p[1] = uint8_t(v >> 8); }
void PutLE32(uint8_t* p, uint32_t v) {
  for (int i = 0; i < 4; ++i) p[i] = uint8_t(v >> (8 * i));
}
uint16_t GetLE16(const uint8_t* p) { return uint16_t(p[0] | p[1] << 8); }
uint32_t GetLE32(const uint8_t* p) {
  return uint32_t(p[0]) | uint32_t(p[1]) << 8 | uint32_t(p[2]) << 16 | uint32_t(p[3]) << 24;
}

bool ReadFile(const std::filesystem::path& path, std::vector<uint8_t>& out) {
  std::ifstream in(path, std::ios::binary);
  if (!in) return false;
  out.assign(std::istreambuf_iterator<char>(in), std::istreambuf_iterator<char>());
  return true;
}

// The first word of a save file is the game's size word 0x4EED (big-endian):
// a cheap check that the bytes are a save at all.
bool LooksLikeSave(const std::vector<uint8_t>& file) {
  return file.size() >= kMinFile && file.size() <= kMaxFile && file[0] == 0 && file[1] == 0 &&
         file[2] == 0x4E && file[3] == 0xED;
}

// GUEST: the whole file is here -> keep it as the session save, then load it.
void TakeFile(std::vector<uint8_t> file, uint16_t start) {
  if (!LooksLikeSave(file)) {
    REXLOG_WARN("Online: the host's save (start {}) isn't a save file ({} bytes): not loaded", start,
                file.size());
    SetLast("received a file that isn't a save");
    return;
  }
  std::string error;
  {
    std::lock_guard files(save_files::Lock());
    std::error_code ec;
    std::filesystem::create_directories(save_files::OnlineFolder(), ec);
    if (!save_files::WriteWholeFile(save_files::FileOf(save_files::kOnlineSessionNumber), file,
                                    &error)) {
      REXLOG_WARN("Online: the host's save couldn't be kept: {}", error);
      SetLast("couldn't write the session save: " + error);
      return;
    }
  }
  REXLOG_INFO("Online: the host's save arrived (start {}, {} bytes): loading it", start, file.size());
  session_sync::BeginStart(start);
  SetLast(fmt::format("start {}: host's save received ({} bytes), loading", start, file.size()));
  quick_load::LoadFromMainMenu(save_files::kOnlineSessionNumber);
}

}  // namespace

bool HostStart(int number, std::string* why) {
  if (!Active() || !IsHost()) {
    *why = "not hosting a session";
    return false;
  }
  if (!save_files::Exists(number)) {
    *why = fmt::format("no save {}", number);
    return false;
  }
  quick_load::LoadFromMainMenu(number);  // its LoadGame sends the file (OnLoadGame)
  return true;
}

// The host's start in save `number` (it is about to load it, or a New Game
// just wrote it): the whole file to every guest. `how` for the log.
static void SendSave(int number, const char* how) {
  std::vector<uint8_t> file;
  {
    std::lock_guard files(save_files::Lock());
    if (!ReadFile(save_files::FileOf(number), file)) {
      REXLOG_WARN("Online: save {} couldn't be read: the guests get no game", number);
      return;
    }
  }
  if (!LooksLikeSave(file)) {
    REXLOG_WARN("Online: save {} isn't a save file ({} bytes): the guests get no game", number,
                file.size());
    return;
  }
  uint16_t start;
  {
    std::lock_guard lock(g_mutex);
    start = ++g_sent;
    if (start == 0) start = g_sent = 1;  // 0 = "none" on the guests
  }
  session_sync::BeginStart(start);
  // Every chunk on the reliable channel, in order.
  std::vector<uint8_t> packet(kHeader + kChunk);
  for (size_t offset = 0; offset < file.size(); offset += kChunk) {
    const size_t len = std::min(kChunk, file.size() - offset);
    packet[0] = kMsgStartGame;
    PutLE16(&packet[1], start);
    PutLE32(&packet[3], uint32_t(offset));
    PutLE32(&packet[7], uint32_t(file.size()));
    PutLE16(&packet[11], uint16_t(len));
    std::memcpy(&packet[kHeader], file.data() + offset, len);
    BroadcastFromHost(packet.data(), kHeader + len, /*reliable=*/true);
  }
  REXLOG_INFO("Online: starting the game in save {} ({}: {} bytes sent to the guests, start {})", number,
              how, file.size(), start);
  SetLast(fmt::format("start {}: save {} sent ({}, {} bytes)", start, number, how, file.size()));
}

void OnLoadGame(int number) {
  if (!Active() || !IsHost() || more_players::InPlay() ||
      number == save_files::kOnlineSessionNumber) {
    return;
  }
  SendSave(number, "loaded");
}

void Install() {
  // SaveGameScreen 289's ExitSaveSuccessful 292: in the menus only a New Game
  // saves there (its first save, before the level; the save library names it).
  constexpr int32_t kSaveGameScreen = 289, kExitSaveSuccessful = 292;
  fight_tree::AddFrontEndExitListener([](PPCContext&, uint8_t*, int32_t from, int32_t exit) {
    if (from != kSaveGameScreen || exit != kExitSaveSuccessful) return;
    if (!Active() || !IsHost() || more_players::InPlay()) return;
    const int number = save_library::GameInProgress();
    if (number <= 0 || number == save_files::kOnlineSessionNumber) return;
    SendSave(number, "a new game's first save");
  });
}

void OnReceive(const uint8_t* data, size_t size) {
  if (IsHost() || size < kHeader) return;
  const uint16_t start = GetLE16(data + 1);
  const uint32_t offset = GetLE32(data + 3);
  const uint32_t total = GetLE32(data + 7);
  const uint16_t len = GetLE16(data + 11);
  if (start == 0 || total < kMinFile || total > kMaxFile || size < kHeader + len ||
      uint64_t(offset) + len > total) {
    return;
  }
  std::vector<uint8_t> done;
  {
    std::lock_guard lock(g_mutex);
    if (start != g_receiving) {  // a new start: begin again
      g_receiving = start;
      g_file.assign(total, 0);
      g_have = 0;
    }
    if (g_file.size() != total || offset != g_have) return;  // out of order (shouldn't be)
    std::memcpy(g_file.data() + offset, data + kHeader, len);
    g_have += len;
    if (g_have < total) return;
    done.swap(g_file);
    g_have = 0;
  }
  TakeFile(std::move(done), start);
}

void Reset() {
  std::lock_guard lock(g_mutex);
  g_receiving = 0;
  g_file.clear();
  g_have = 0;
}

std::string DebugStatus() {
  std::lock_guard lock(g_mutex);
  std::string line = "start: " + (g_last.empty() ? std::string("none yet") : g_last);
  if (!g_file.empty()) line += fmt::format(" (receiving {}/{} bytes)", g_have, g_file.size());
  if (quick_load::Pending()) line += " [waiting for the main menu]";
  return line + "\n";
}

}  // namespace net::session_start
