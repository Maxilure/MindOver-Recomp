// debug/name_keys.cpp -- see name_keys.h
#include "debug/name_keys.h"

#include <array>
#include <atomic>
#include <bit>
#include <cmath>
#include <cstring>
#include <mutex>
#include <unordered_map>

#include <fmt/format.h>
#include <rex/ppc/context.h>
#include <rex/ppc/func.h>
#include <rex/system/kernel_state.h>

#include "guest_memory.h"
#include "players/more_players.h"

namespace name_keys {
namespace {

std::mutex g_mutex;
std::unordered_map<uint64_t, std::string> g_names;
// Object -> its key when it was last seen (an address used again by another
// object is told apart by it).
std::unordered_map<uint32_t, uint64_t> g_objects;

// The keys made lately, so that a name asked for again and again (some are,
// every frame) costs one comparison and no lock.
std::array<std::atomic<uint64_t>, 4096> g_recent{};
std::array<std::atomic<uint32_t>, 4096> g_recent_objects{};

constexpr size_t kMaxNames = 60000, kMaxObjects = 20000, kLongestName = 96;

uint8_t* Base() { return rex::system::kernel_memory()->virtual_membase(); }

uint32_t Word(uint32_t address) {
  uint32_t v;
  std::memcpy(&v, GuestPtr(Base(), address), 4);
  return std::byteswap(v);
}
float Float(uint32_t address) { return std::bit_cast<float>(Word(address)); }

}  // namespace

std::string NameOf(uint64_t key) {
  {
    std::lock_guard lock(g_mutex);
    if (auto it = g_names.find(key); it != g_names.end()) return it->second;
  }
  return fmt::format("#{:016X}", key);
}

std::string ObjectNear(const float position[3], float reach) {
  uint64_t best_key = 0;
  float best = reach * reach;
  {
    std::lock_guard lock(g_mutex);
    for (auto it = g_objects.begin(); it != g_objects.end();) {
      const uint32_t object = it->first;
      // Gone, or another object at the same address by now: forgotten.
      if (!guest_memory::Readable(object, 48) ||
          (uint64_t(Word(object + 8)) << 32 | Word(object + 12)) != it->second) {
        it = g_objects.erase(it);
        continue;
      }
      const uint64_t key = it->second;
      ++it;
      const uint32_t matrix = Word(object + 44);  // its place in the world: +48
      if (!matrix || !guest_memory::Readable(matrix + 48, 12)) continue;
      bool player = false;
      for (int p = 0; p < 4; ++p) player |= more_players::CharacterOfPlayer(p) == object;
      if (player) continue;
      float d = 0;
      for (int i = 0; i < 3; ++i) {
        const float away = Float(matrix + 48 + 4 * i) - position[i];
        d += away * away;
      }
      if (d < best) {
        best = d;
        best_key = key;
      }
    }
  }
  return best_key ? NameOf(best_key) : std::string();
}

}  // namespace name_keys

using namespace name_keys;

// Name -> key (r3 = the text, r4 = the start value, 0 for a whole name).
extern "C" REX_FUNC(__imp__sub_82356F08);
extern "C" REX_FUNC(sub_82356F08) {
  const uint32_t text = ctx.r3.u32;
  const bool whole = ctx.r4.u64 == 0;
  __imp__sub_82356F08(ctx, base);
  const uint64_t key = ctx.r3.u64;
  if (!text || !whole || !key) return;
  auto& recent = g_recent[(key ^ key >> 17) % g_recent.size()];
  if (recent.load(std::memory_order_relaxed) == key) return;
  recent.store(key, std::memory_order_relaxed);
  // (The original has just read the text to its end: it is readable.)
  const char* name = reinterpret_cast<const char*>(GuestPtr(base, text));
  const size_t length = strnlen(name, kLongestName);
  std::lock_guard lock(g_mutex);
  if (g_names.size() < kMaxNames) g_names.try_emplace(key, name, length);
}

// "This object is here now": r3 = the zone manager, r4 = the object.
extern "C" REX_FUNC(__imp__sub_822E6C90);
extern "C" REX_FUNC(sub_822E6C90) {
  const uint32_t object = ctx.r4.u32;
  __imp__sub_822E6C90(ctx, base);
  auto& recent = g_recent_objects[(object >> 4) % g_recent_objects.size()];
  if (!object || recent.load(std::memory_order_relaxed) == object) return;
  recent.store(object, std::memory_order_relaxed);
  const uint64_t key = uint64_t(Word(object + 8)) << 32 | Word(object + 12);
  std::lock_guard lock(g_mutex);
  if (g_objects.size() < kMaxObjects) g_objects[object] = key;
}
