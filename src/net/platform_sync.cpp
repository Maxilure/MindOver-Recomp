// net/platform_sync.cpp -- see platform_sync.h.

#include "platform_sync.h"

#include <algorithm>
#include <chrono>
#include <cmath>
#include <cstring>
#include <mutex>
#include <unordered_map>
#include <vector>

#include <fmt/format.h>

#include <rex/cvar.h>
#include <rex/logging.h>
#include <rex/ppc/context.h>
#include <rex/ppc/func.h>
#include <rex/system/kernel_state.h>
#include <rex/system/xmemory.h>

#include "../guest_memory.h"
#include "../players/more_players.h"
#include "state_sync.h"
#include "world_sync.h"

REXCVAR_DEFINE_BOOL(debug_online_platform_sync, true, "CrashMoM",
                    "Online test: false = every PC works out the balancing platforms' tilt alone, as before 2026-12-29");

namespace net {
void BroadcastFromHost(const uint8_t* data, size_t size, bool reliable);
}

namespace net::platform_sync {
namespace {

using Clock = std::chrono::steady_clock;
using std::chrono::milliseconds;

constexpr uint32_t kAngleX = 0x118, kAngleZ = 0x120, kSpeedX = 0x124, kSpeedZ = 0x12C, kKind = 0x190;
constexpr uint32_t kRollingLog = 7;
constexpr uint32_t kActorName = 8, kActorMatrix = 44;
constexpr size_t kHead = 10, kItem = 36, kMaxItems = 24;
constexpr auto kSendEvery = milliseconds(50);
constexpr auto kKeepSending = std::chrono::seconds(3);  // after it came to rest: the last word gets through
constexpr auto kTooOld = milliseconds(1500);            // no news for so long: this PC's own again
constexpr float kSamePlace = 3.0f;
constexpr float kEase = 5.0f;  // per second: how fast a guest's tilt goes to the host's

uint32_t Read32(uint32_t a) {
  const uint8_t* p = rex::system::kernel_memory()->TranslateVirtual<uint8_t*>(a);
  return uint32_t(p[0]) << 24 | uint32_t(p[1]) << 16 | uint32_t(p[2]) << 8 | p[3];
}
float ReadF(uint32_t a) {
  const uint32_t w = Read32(a);
  float f;
  std::memcpy(&f, &w, 4);
  return f;
}
void WriteF(uint32_t a, float f) {
  uint32_t w;
  std::memcpy(&w, &f, 4);
  uint8_t* p = rex::system::kernel_memory()->TranslateVirtual<uint8_t*>(a);
  p[0] = uint8_t(w >> 24), p[1] = uint8_t(w >> 16), p[2] = uint8_t(w >> 8), p[3] = uint8_t(w);
}
void Put32(uint8_t* p, uint32_t v) {
  for (int i = 0; i < 4; ++i) p[i] = uint8_t(v >> (8 * i));
}
uint32_t Get32(const uint8_t* p) { return p[0] | p[1] << 8 | p[2] << 16 | uint32_t(p[3]) << 24; }
void PutF(uint8_t* p, float f) {
  uint32_t w;
  std::memcpy(&w, &f, 4);
  Put32(p, w);
}
float GetF(const uint8_t* p) {
  const uint32_t w = Get32(p);
  float f;
  std::memcpy(&f, &w, 4);
  return std::isfinite(f) ? f : 0.0f;
}

struct Tilt {
  uint32_t name[2] = {};
  float place[3] = {};
  float angle[2] = {}, speed[2] = {};  // x, z
  Clock::time_point when;  // guest: when it came; host: when it last moved
};

std::unordered_map<uint32_t, Tilt> g_here;  // HOST, main thread: behaviour -> as of its last update
std::mutex g_mutex;                         // guards the guest's news
std::vector<Tilt> g_news;                   // GUEST
uint32_t g_number = 0, g_newest = 0, g_sent = 0, g_eased = 0;
float g_worst = 0.0f;  // the biggest difference a guest had to ease (the console's `online`)
Clock::time_point g_last_sent{};

bool On() {
  return net::Active() && more_players::InPlay() && !more_players::Loading() &&
         REXCVAR_GET(debug_online_platform_sync);
}
bool Describe(uint32_t behaviour, uint32_t actor, Tilt& t) {
  if (actor < 0x40000000u || !guest_memory::Readable(actor, 48) || !guest_memory::Readable(behaviour, 0x194)) return false;
  const uint32_t m = Read32(actor + kActorMatrix);
  if (m < 0x40000000u || !guest_memory::Readable(m + 48, 12)) return false;
  for (uint32_t i = 0; i < 2; ++i) t.name[i] = Read32(actor + kActorName + 4 * i);
  for (uint32_t i = 0; i < 3; ++i) t.place[i] = ReadF(m + 48 + 4 * i);
  t.angle[0] = ReadF(behaviour + kAngleX), t.angle[1] = ReadF(behaviour + kAngleZ);
  t.speed[0] = ReadF(behaviour + kSpeedX), t.speed[1] = ReadF(behaviour + kSpeedZ);
  return std::isfinite(t.angle[0] + t.angle[1] + t.speed[0] + t.speed[1]);
}
bool Same(const Tilt& a, const Tilt& b) {
  if (a.name[0] != b.name[0] || a.name[1] != b.name[1]) return false;
  float d2 = 0;
  for (int i = 0; i < 3; ++i) d2 += (a.place[i] - b.place[i]) * (a.place[i] - b.place[i]);
  return d2 < kSamePlace * kSamePlace;
}

// HOST, after the update: note it, and whether it moves.
void Note(uint32_t behaviour, uint32_t actor) {
  Tilt t;
  if (!Describe(behaviour, actor, t)) return;
  const auto now = Clock::now();
  const auto it = g_here.find(behaviour);
  const bool known = it != g_here.end() && Same(it->second, t);
  const bool moves = std::abs(t.speed[0]) + std::abs(t.speed[1]) > 1e-4f ||
                     (known && std::abs(it->second.angle[0] - t.angle[0]) + std::abs(it->second.angle[1] - t.angle[1]) > 1e-5f);
  if (moves) t.when = now;
  else if (known) t.when = it->second.when;
  else return;  // never moved: nothing to say
  g_here[behaviour] = t;
}

// GUEST, before the update: toward the host's.
void Ease(uint32_t behaviour, uint32_t actor, float dt) {
  Tilt here;
  if (!(dt > 0.0f) || !Describe(behaviour, actor, here)) return;
  Tilt host;
  {
    std::lock_guard lock(g_mutex);
    const auto it = std::find_if(g_news.begin(), g_news.end(), [&](const Tilt& t) { return Same(t, here); });
    if (it == g_news.end() || Clock::now() - it->when > kTooOld) return;
    host = *it;
  }
  // Where it is by now over there: it turned on since (half a round trip + the
  // news' age), at most 0.4 s ahead.
  const float age = std::min(0.4f, float(net::RttMs()) * 0.0005f +
                                       std::chrono::duration<float>(Clock::now() - host.when).count());
  const float share = 1.0f - std::exp(-kEase * dt);
  const bool rolls = Read32(behaviour + kKind) == kRollingLog;
  constexpr uint32_t kAngles[2] = {kAngleX, kAngleZ}, kSpeeds[2] = {kSpeedX, kSpeedZ};
  for (int i = 0; i < 2; ++i) {
    float apart = host.angle[i] + host.speed[i] * age - here.angle[i];
    if (rolls && i == 1) apart = std::remainder(apart, 6.2831853f);
    g_worst = std::max(g_worst, std::abs(apart));
    if (apart != 0.0f) WriteF(behaviour + kAngles[i], here.angle[i] + apart * share);
    WriteF(behaviour + kSpeeds[i], here.speed[i] + (host.speed[i] - here.speed[i]) * share);
  }
  ++g_eased;
}

}  // namespace

void Tick(PPCContext&) {
  if (!On() || !net::IsHost() || g_here.empty()) return;
  const auto now = Clock::now();
  if (now - g_last_sent < kSendEvery) return;
  g_last_sent = now;
  std::erase_if(g_here, [&](const auto& t) { return now - t.second.when > kKeepSending; });
  std::vector<uint8_t> m(kHead);
  size_t count = 0;
  for (const auto& [behaviour, t] : g_here) {
    if (count == kMaxItems) break;
    const size_t at = m.size();
    m.resize(at + kItem);
    uint8_t* p = m.data() + at;
    for (int i = 0; i < 2; ++i) Put32(p + 4 * i, t.name[i]);
    for (int i = 0; i < 3; ++i) PutF(p + 8 + 4 * i, t.place[i]);
    for (int i = 0; i < 2; ++i) PutF(p + 20 + 4 * i, t.angle[i]), PutF(p + 28 + 4 * i, t.speed[i]);
    ++count;
  }
  if (!count) return;
  m[0] = kMsgPlatforms;
  Put32(m.data() + 1, world_sync::Epoch());
  Put32(m.data() + 5, ++g_number);
  m[9] = uint8_t(count);
  BroadcastFromHost(m.data(), m.size(), false);
  ++g_sent;
}

void OnReceive(const uint8_t* data, size_t size, bool is_host) {
  if (is_host || size < kHead || Get32(data + 1) != world_sync::Epoch()) return;
  const size_t count = data[9];
  if (count > kMaxItems || size < kHead + count * kItem) return;
  std::lock_guard lock(g_mutex);
  const uint32_t number = Get32(data + 5);
  if (g_newest && int32_t(number - g_newest) <= 0) return;  // an older one, late
  g_newest = number;
  const auto now = Clock::now();
  for (size_t k = 0; k < count; ++k) {
    const uint8_t* p = data + kHead + k * kItem;
    Tilt t;
    for (int i = 0; i < 2; ++i) t.name[i] = Get32(p + 4 * i);
    for (int i = 0; i < 3; ++i) t.place[i] = GetF(p + 8 + 4 * i);
    for (int i = 0; i < 2; ++i) t.angle[i] = GetF(p + 20 + 4 * i), t.speed[i] = GetF(p + 28 + 4 * i);
    t.when = now;
    const auto it = std::find_if(g_news.begin(), g_news.end(), [&](const Tilt& o) { return Same(o, t); });
    if (it != g_news.end()) *it = t;
    else g_news.push_back(t);
  }
  std::erase_if(g_news, [&](const Tilt& t) { return now - t.when > kTooOld; });
}

void Reset() {
  std::lock_guard lock(g_mutex);
  g_news.clear();
  g_newest = 0;
}

std::string DebugStatus() {
  std::string s = fmt::format("platform_sync: sent {} eased {} worst apart {:.3f} rad", g_sent, g_eased, g_worst);
  g_worst = 0.0f;
  return s;
}

}  // namespace net::platform_sync

// CBounceBehaviour::Update (f1 = time, r3 = the behaviour, r4 = the actor).
extern "C" REX_FUNC(__imp__sub_8212ABB0);
extern "C" REX_FUNC(sub_8212ABB0) {
  using namespace net::platform_sync;
  if (!On()) {
    __imp__sub_8212ABB0(ctx, base);
    return;
  }
  const uint32_t behaviour = ctx.r3.u32, actor = ctx.r4.u32;
  if (!net::IsHost()) Ease(behaviour, actor, float(ctx.f1.f64));
  __imp__sub_8212ABB0(ctx, base);
  if (net::IsHost()) Note(behaviour, actor);
}
