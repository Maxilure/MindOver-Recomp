// "Somebody is in this spot", said by their own PC: see trigger_sync.h.
#include "trigger_sync.h"

#include <chrono>
#include <map>
#include <mutex>

#include <rex/logging.h>
#include <rex/ppc/context.h>
#include <rex/system/kernel_state.h>
#include <rex/system/xmemory.h>

#include "../guest_memory.h"
#include "../players/more_players.h"
#include "state_sync.h"
#include "world_sync.h"

namespace net {
void SendToHost(const uint8_t* data, size_t size, bool reliable);
}

namespace net::trigger_sync {
namespace {

using Clock = std::chrono::steady_clock;
constexpr uint32_t kVolumeName = 0x0C, kWho = 0x14;  // CRequirementTriggerVolume
constexpr auto kSayAgain = std::chrono::milliseconds(500), kForget = std::chrono::milliseconds(2000);

uint32_t Read32(uint32_t a) {
  const uint8_t* p = rex::system::kernel_memory()->TranslateVirtual<uint8_t*>(a);
  return uint32_t(p[0]) << 24 | uint32_t(p[1]) << 16 | uint32_t(p[2]) << 8 | p[3];
}

// Guest: the volumes our player is in; `asked` = the last time a script asked
// and found them there (scripts ask every frame while they wait at that step).
struct Mine {
  Clock::time_point asked, said;
};
std::map<uint64_t, Mine> g_mine;  // game main thread
// Host: who said they are in which.
std::mutex g_mutex;
std::map<uint64_t, Clock::time_point> g_in[4];

void Say(uint64_t name, bool in) {
  uint8_t m[15] = {kMsgInVolume, uint8_t(std::max(0, net::LocalSlot()))};
  for (int i = 0; i < 8; ++i) m[2 + i] = uint8_t(name >> (8 * i));
  m[10] = in;
  const uint32_t epoch = world_sync::Epoch();
  for (int i = 0; i < 4; ++i) m[11 + i] = uint8_t(epoch >> (8 * i));
  net::SendToHost(m, sizeof(m), true);
}

}  // namespace

void OnReceive(const uint8_t* data, size_t size, int slot) {
  if (size < 15 || slot < 0 || slot >= 4) return;
  uint64_t name = 0;
  for (int i = 0; i < 8; ++i) name |= uint64_t(data[2 + i]) << (8 * i);
  const uint32_t epoch = data[11] | data[12] << 8 | data[13] << 16 | uint32_t(data[14]) << 24;
  std::lock_guard lock(g_mutex);
  if (data[10] && epoch == world_sync::Epoch()) {
    g_in[slot][name] = Clock::now();
  } else {
    g_in[slot].erase(name);
  }
}

void AfterCheck(PPCContext& ctx, uint32_t requirement, bool inside) {
  if (!net::Active() || !more_players::InPlay() || more_players::Loading()) return;
  if (!guest_memory::Readable(requirement, 0x18)) return;
  const uint64_t name = uint64_t(Read32(requirement + kVolumeName)) << 32 | Read32(requirement + kVolumeName + 4);
  if (!name) return;
  const auto now = Clock::now();
  if (!net::IsHost()) {
    if (!inside) return;
    const auto [it, fresh] = g_mine.try_emplace(name, Mine{now, now});
    it->second.asked = now;
    if (fresh) Say(name, true);
    return;
  }
  if ((ctx.r3.u32 & 0xFF) != 0) return;  // yes already
  const int32_t who = int32_t(Read32(requirement + kWho));
  std::lock_guard lock(g_mutex);
  for (int p = 0; p < 4; ++p) {
    if (who != -4 && who != -2 && who != p) continue;
    const auto it = g_in[p].find(name);
    if (it == g_in[p].end() || now - it->second > kForget || !(net::ConnectedMask() & (1u << p))) continue;
    ctx.r3.u64 = 1;
    static int told = 0;
    if (told++ < 40 && net::DebugTraceOn()) {
      REXLOG_INFO("OnlineTrace: P{} is in trigger volume {:016X} (their PC says so, their copy isn't yet)", p + 1, name);
    }
    return;
  }
}

void Tick() {
  if (net::IsHost()) return;
  const auto now = Clock::now();
  for (auto it = g_mine.begin(); it != g_mine.end();) {
    Mine& m = it->second;
    // Not found there any more, or the script went on and doesn't ask: said
    // for half a second longer (the host's script may be a moment behind), then
    // taken back.
    if (now - m.asked > kSayAgain) {
      Say(it->first, false);
      it = g_mine.erase(it);
      continue;
    }
    if (now - m.said > kSayAgain) m.said = now, Say(it->first, true);
    ++it;
  }
}

void Reset() {
  g_mine.clear();
  std::lock_guard lock(g_mutex);
  for (auto& in : g_in) in.clear();
}

}  // namespace net::trigger_sync
