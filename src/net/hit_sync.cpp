// One player's punch on another, on every screen: see hit_sync.h.
#include "hit_sync.h"

#include <algorithm>
#include <chrono>
#include <cmath>
#include <cstring>
#include <deque>
#include <map>
#include <mutex>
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

extern "C" REX_FUNC(__imp__sub_82137CF0);  // CDamagerBehaviour: a message (r3 it, r4 actor, r5 message)
extern "C" REX_FUNC(__imp__sub_82250DA8);  // where two surfaces touch (r3 = 3 floats out)
extern "C" REX_FUNC(sub_82138C48);         // flash + sounds of a hit (r3 damager, r4 record, r5/r6 surfaces)
extern "C" REX_FUNC(sub_820B0B70);         // send a message (r3 actor, r4 message)
extern "C" REX_FUNC(sub_820B1D10);         // set a reference (r3 where, r4 object)
extern "C" REX_FUNC(sub_820B5128);         // make message 12 (r3 where, r4 subtype, r5 its data)
extern "C" REX_FUNC(sub_820B51A0);         // ... and take it apart

REXCVAR_DEFINE_BOOL(debug_online_miss_hits, false, "CrashMoM",
                    "Online test: this PC notices no contact between two players itself (the other PC's report "
                    "has to make the hit)");

namespace net {
void BroadcastFromHost(const uint8_t* data, size_t size, bool reliable);
void SendToHost(const uint8_t* data, size_t size, bool reliable);
}

namespace net::hit_sync {
namespace {

using Clock = std::chrono::steady_clock;
using std::chrono::milliseconds;

// How long a report waits for this PC's own contact (a copy swings and stands
// a few hundredths of a second behind its owner).
constexpr auto kWaitForOwn = milliseconds(120);
// How old the other half of the same hit can be. Reports come back after a
// round trip, so the window is wide; two punches in it are kept apart by
// pairing them in order, one report and one contact per hit.
constexpr auto kSameHit = milliseconds(800);
// A contact dropped as "made already" is repeated every frame until the swing
// is over (the hit's own list doesn't know the victim).
constexpr auto kStillTouching = milliseconds(150);
constexpr float kTooFar = 8.0f, kTooFarProp = 20.0f;  // bodies further apart here: no hit made
constexpr float kTooFarShot = 80.0f;  // a shot flies far; how far its player stands away matters little

constexpr uint32_t kDamagerVtable = 0x8202D6EC, kDamagerActor = 0x1C, kDamagerHit = 0x24;
constexpr uint32_t kDamagerScorer = 0x30, kDamagerAttack = 0x34;
constexpr uint32_t kHitFrom = 0x14, kHitPlace = 0x18, kHitAttack = 0x24, kHitScorer = 0x28, kHitFlash = 0x2C;
constexpr uint32_t kHitFlashSize = 0x34, kHitStrength = 0x38, kHitDamage = 0x3C, kHitPush = 0x40;
constexpr uint32_t kHitKind = 0x58, kHitStrength2 = 0x5C, kHitFlags = 0x60, kHitList = 0x64, kHitListEnd = 0xA4;
constexpr uint32_t kSpareHit = 0x8259AD5C, kSpareHitInUse = 0x8259AD60;
constexpr uint32_t kDataVtable = 0x8202149C;
constexpr uint32_t kActorMatrix = 44, kActorFlags = 0x34;

enum Source : uint8_t { kOwn = 1, kFromAttacker = 2, kFromDefender = 4 };

// kMsgHit: [1] attacker's slot, [2] defender's slot or kProp, [3] sender's slot,
// [4] bit 0 attacker rides, bit 1 defender rides, [5..8] area epoch,
// [9..12] the damager's place in the attacker's body, [13..52] ten words of
// the hit (kWords), [53..64] where they touched, from the defender's body.
constexpr uint32_t kWords[10] = {kHitAttack, kHitScorer, kHitFlash, kHitFlash + 4, kHitFlashSize,
                                 kHitStrength, kHitDamage, kHitPush, kHitKind, kHitStrength2};
constexpr size_t kBytes = 82;  // ... [65] flags (the top two bits); a prop's name [66..69] + place [70..81]
constexpr uint8_t kProp = 0xFF, kEnemy = 0xFE;  // an enemy: its net id in [66..69]

// Who was hit: a player (0-3) or a breakable prop / an enemy (its actor here;
// between PCs a prop goes by its name and the place it was put at, an enemy by
// its net id, world_sync).
constexpr uint32_t kPropBase = 16;
// In the damager's place: a SHOT (a mask's, a titan's projectile), which is an
// actor of its own that other PCs don't share. Its hit is made from the
// player's body, at the spot the shot came from.
constexpr uint32_t kShot = 0xFFFC;
// ... or a damager that isn't inside the body's own memory: Crash's fists and
// feet are at the same place in his body on every PC, a titan's are pieces of
// memory of their own. The other PC then takes one it knows of that body.
constexpr uint32_t kElsewhere = 0xFFF8;

struct Report {
  int by = -1;
  uint32_t hurt = 0;
  bool by_rides = false, hurt_rides = false;
  uint32_t damager = 0;  // offset in the attacker's body
  uint32_t words[10]{};
  float at[3]{0.0f, 1.0f, 0.0f};
  uint8_t flags = 0;
  uint32_t enemy = 0;  // its net id, if it is one
};
// One hit as this PC knows it.
struct Hit {
  int by;
  uint32_t hurt;
  uint8_t sources;
  Clock::time_point when;
  bool done;  // handled here (own contact, or made from the report)
  Report report;
};

std::map<uint32_t, std::vector<uint32_t>> g_damagers;    // body -> its damagers that had a message (AnyDamager)
int g_whole = 0;                                         // WholeHitScope
std::deque<Hit> g_hits;                                  // game main thread
std::map<std::pair<int, uint32_t>, Clock::time_point> g_drop_until;  // see kStillTouching
bool g_making = false;                                   // a hit of ours is being handled
bool g_place_forced = false;                             // sub_82250DA8 answers g_place
float g_place[3];
// The contact being handled by a damager now, to be reported when it is done.
struct Contact {
  uint32_t damager = 0, actor = 0;
  bool report = false;
  uint32_t victim = 0;
  Report r;
};
Contact* g_contact = nullptr;
int g_own = 0, g_made = 0, g_late = 0, g_matched = 0;    // the console's line

std::mutex g_mutex;
std::vector<std::pair<Report, Source>> g_inbox;          // network thread -> Tick

uint32_t Read32(uint32_t a) {
  const uint8_t* p = rex::system::kernel_memory()->TranslateVirtual<uint8_t*>(a);
  return uint32_t(p[0]) << 24 | uint32_t(p[1]) << 16 | uint32_t(p[2]) << 8 | p[3];
}
void Write32(uint32_t a, uint32_t v) {
  uint8_t* p = rex::system::kernel_memory()->TranslateVirtual<uint8_t*>(a);
  p[0] = uint8_t(v >> 24), p[1] = uint8_t(v >> 16), p[2] = uint8_t(v >> 8), p[3] = uint8_t(v);
}
uint8_t& Byte(uint32_t a) { return *rex::system::kernel_memory()->TranslateVirtual<uint8_t*>(a); }
float AsFloat(uint32_t w) {
  float f;
  std::memcpy(&f, &w, 4);
  return f;
}
uint32_t AsWord(float f) {
  uint32_t w;
  std::memcpy(&w, &f, 4);
  return w;
}
bool Ok(uint32_t a, uint32_t bytes) { return a >= 0x40000000u && guest_memory::Readable(a, bytes); }
void Put32(uint8_t* p, uint32_t v) {
  for (int i = 0; i < 4; ++i) p[i] = uint8_t(v >> (8 * i));
}
uint32_t Get32(const uint8_t* p) { return p[0] | p[1] << 8 | p[2] << 16 | uint32_t(p[3]) << 24; }

void Call(void (*fn)(PPCContext&, uint8_t*), PPCContext& ctx, uint8_t* base, uint32_t r3, uint32_t r4 = 0,
          uint32_t r5 = 0, uint32_t r6 = 0) {
  const PPCContext saved = ctx;
  ctx.r3.u64 = r3, ctx.r4.u64 = r4, ctx.r5.u64 = r5, ctx.r6.u64 = r6;
  fn(ctx, base);
  ctx = saved;
}

bool PlaceOf(uint32_t actor, float out[3]) {
  if (!Ok(actor, 64) || (Byte(actor + kActorFlags) & 0x60)) return false;  // being taken away
  const uint32_t m = Read32(actor + kActorMatrix);
  if (!Ok(m + 48, 12)) return false;
  for (int i = 0; i < 3; ++i) out[i] = AsFloat(Read32(m + 48 + 4 * uint32_t(i)));
  return true;
}

uint32_t BodyOf(int p, bool rides) {
  return rides ? more_players::TitanOfPlayer(p) : more_players::CharacterOfPlayer(p);
}

std::string NameOf(uint32_t hurt) {
  return hurt >= kPropBase ? fmt::format("{:08X}", hurt) : fmt::format("P{}", hurt + 1);
}

// The hit `source` tells of: the oldest one of this pair it hasn't told of yet,
// or a new one.
Hit& Find(int by, uint32_t hurt, Source source, bool& fresh) {
  const auto now = Clock::now();
  while (!g_hits.empty() && now - g_hits.front().when > 2 * kSameHit) g_hits.pop_front();
  for (Hit& h : g_hits) {
    if (h.by == by && h.hurt == hurt && !(h.sources & source) && now - h.when < kSameHit) {
      h.sources |= source;
      fresh = false;
      return h;
    }
  }
  g_hits.push_back(Hit{by, hurt, uint8_t(source), now, false, {}});
  fresh = true;
  return g_hits.back();
}

void Send(const Report& r) {
  const bool prop = r.hurt >= kPropBase && !r.enemy;
  uint8_t m[kBytes] = {kMsgHit, uint8_t(r.by), r.enemy ? kEnemy : prop ? kProp : uint8_t(r.hurt), uint8_t(std::max(0, net::LocalSlot())),
                       uint8_t((r.by_rides ? 1 : 0) | (r.hurt_rides ? 2 : 0))};
  Put32(m + 5, world_sync::Epoch());
  Put32(m + 9, r.damager);
  for (int i = 0; i < 10; ++i) Put32(m + 13 + 4 * i, r.words[i]);
  for (int i = 0; i < 3; ++i) Put32(m + 53 + 4 * i, AsWord(r.at[i]));
  m[65] = r.flags;
  if (r.enemy) Put32(m + 66, r.enemy);
  if (prop) {
    uint32_t hash = 0;
    float place[3];
    if (!world_sync::PropPlacement(r.hurt, hash, place)) return;
    Put32(m + 66, hash);
    for (int i = 0; i < 3; ++i) Put32(m + 70 + 4 * i, AsWord(place[i]));
  }
  if (net::IsHost()) {
    BroadcastFromHost(m, sizeof(m), true);
  } else {
    net::SendToHost(m, sizeof(m), true);
  }
}

bool DamagerOf(uint32_t damager, uint32_t body) {
  return Ok(damager, 0x60) && Read32(damager) == kDamagerVtable && Read32(damager + kDamagerActor) == body;
}
// A damager of this body, best one that is doing the same attack: it only
// shows the flash and plays the sounds, the hit itself is in the report.
uint32_t AnyDamager(uint32_t body, uint32_t attack) {
  uint32_t any = 0;
  if (const auto it = g_damagers.find(body); it != g_damagers.end()) {
    for (const uint32_t d : it->second) {
      if (!DamagerOf(d, body)) continue;
      if (Read32(d + kDamagerAttack) == attack) return d;
      any = d;
    }
  }
  if (any) return any;
  for (uint32_t o = 0; o < 0x4000 && Ok(body + o, 0x60); o += 4) {
    if (DamagerOf(body + o, body)) return body + o;
  }
  return 0;
}

// The hit of a report, through the game's own message (as sub_82137CF0 does).
void Make(PPCContext& ctx, uint8_t* base, const Report& r) {
  const bool prop = r.hurt >= kPropBase;
  const uint32_t from = BodyOf(r.by, r.by_rides);
  const uint32_t victim = prop ? r.hurt : BodyOf(int(r.hurt), r.hurt_rides);
  const bool shot = r.damager == kShot;
  const float limit = shot ? kTooFarShot : prop ? kTooFarProp : kTooFar;
  float a[3], v[3];
  const char* why = nullptr;
  uint32_t damager = from && r.damager < kElsewhere ? from + r.damager : 0;
  if (from && !DamagerOf(damager, from)) damager = AnyDamager(from, r.words[0]);  // (none: no flash, but the hit counts)
  if (!from || !victim || !PlaceOf(from, a) || !PlaceOf(victim, v)) {
    why = "a body isn't here";
  } else if ((a[0] - v[0]) * (a[0] - v[0]) + (a[1] - v[1]) * (a[1] - v[1]) + (a[2] - v[2]) * (a[2] - v[2]) > limit * limit) {
    why = "too far apart here";
  } else if (Byte(kSpareHitInUse)) {
    why = "the spare hit is in use";
  }
  if (why) {
    if (net::DebugTraceOn()) REXLOG_INFO("OnlineTrace: hit P{} -> {} not made: {}", r.by + 1, NameOf(r.hurt), why);
    if (r.enemy) world_sync::QueueDamage(r.enemy, -AsFloat(r.words[6]));  // its damage at least
    return;
  }
  static uint32_t scratch = 0;  // [0] the message's data (vtable, hit), [0x10] the message
  if (!scratch) scratch = rex::system::kernel_memory()->SystemHeapAlloc(0x100);
  if (!scratch) return;
  Write32(scratch, kDataVtable);
  Write32(scratch + 4, 0);  // no hit: the maker takes the spare one, emptied
  Call(sub_820B5128, ctx, base, scratch + 0x10, 0, scratch);
  const uint32_t hit = Read32(scratch + 4);
  if (!Ok(hit, 0xA8)) return;
  Call(sub_820B1D10, ctx, base, hit + kHitFrom, from);
  // (where it came from: the push goes away from there)
  for (int i = 0; i < 3; ++i) Write32(hit + kHitPlace + 4 * uint32_t(i), AsWord(shot ? v[i] + r.at[i] : a[i]));
  for (int i = 0; i < 10; ++i) Write32(hit + kWords[i], r.words[i]);
  Byte(hit + kHitFlags) = uint8_t((Byte(hit + kHitFlags) & 0x3F) | (r.flags & 0xC0));
  g_making = true;
  Call(sub_820B0B70, ctx, base, victim, scratch + 0x10);
  const uint32_t end = Read32(hit + kHitListEnd);
  const bool landed = end > hit + kHitList && end <= hit + kHitListEnd;
  if (landed && damager) {
    for (int i = 0; i < 3; ++i) g_place[i] = v[i] + r.at[i];
    const uint32_t own = Read32(damager + kDamagerHit);
    Write32(damager + kDamagerHit, hit);  // it reads the flash's name and size from there
    g_place_forced = true;
    Call(sub_82138C48, ctx, base, damager, Read32(end - 4));
    g_place_forced = false;
    Write32(damager + kDamagerHit, own);
  }
  g_making = false;
  Call(sub_820B51A0, ctx, base, scratch + 0x10);
  ++g_made;
  if (net::DebugTraceOn()) {
    REXLOG_INFO("OnlineTrace: hit P{} -> {} made from the report ({})", r.by + 1, NameOf(r.hurt),
                landed ? "landed" : "didn't land");
  }
}

}  // namespace

namespace {
bool Contacted(uint32_t from, uint32_t victim, uint32_t hit, int by, uint32_t hurt, bool report, bool shot = false) {
  if (g_making) return true;  // our own message
  if (by < 0 || by >= 4) return true;
  // By a projectile, on a player or a prop: no report (hit_sync.h).
  const uint32_t titan = more_players::TitanOfPlayer(by);
  const bool by_rides = shot ? titan != 0 : from && from == titan;
  if (!shot && !by_rides && from != more_players::CharacterOfPlayer(by)) return true;
  if (REXCVAR_GET(debug_online_miss_hits)) return false;
  const auto now = Clock::now();
  const auto pair = std::make_pair(by, hurt);
  if (const auto it = g_drop_until.find(pair); it != g_drop_until.end()) {
    if (now < it->second) {
      it->second = now + kStillTouching;
      return false;
    }
    g_drop_until.erase(it);
  }
  bool fresh = false;
  Hit& h = Find(by, hurt, kOwn, fresh);
  if (h.done) {  // made from a report a moment ago: this is the same punch
    g_drop_until[pair] = now + kStillTouching;
    ++g_late;
    return false;
  }
  h.done = true;
  ++(fresh ? g_own : g_matched);
  if (report && (shot || (g_contact && g_contact->actor == from)) && Ok(hit, 0xA8)) {
    Report lone;
    Report& r = shot ? lone : g_contact->r;
    r = Report{};
    r.by = by, r.hurt = hurt, r.by_rides = by_rides;
    r.hurt_rides = hurt < 4 && victim == more_players::TitanOfPlayer(int(hurt));
    const uint32_t inside = shot ? 0 : g_contact->damager - from;
    r.damager = shot ? kShot : inside < kElsewhere ? inside : kElsewhere;
    for (int i = 0; i < 10; ++i) r.words[i] = Read32(hit + kWords[i]);
    r.flags = uint8_t(Byte(hit + kHitFlags) & 0xC0);
    if (shot) {  // told at once: the shot may be gone after this
      float a[3], v[3];
      if (PlaceOf(from, a) && PlaceOf(victim, v)) {
        for (int i = 0; i < 3; ++i) r.at[i] = std::clamp(a[i] - v[i], -9.0f, 9.0f);
      }
      r.enemy = world_sync::NetIdOfActor(victim);
      Send(r);
      return true;
    }
    g_contact->victim = victim;
    g_contact->report = true;
  }
  return true;
}
}  // namespace

bool OnContact(uint32_t from, uint32_t victim, uint32_t hit, int by, int hurt) {
  if (hurt < 0 || hurt >= 4) return true;
  const int me = net::LocalSlot();
  return Contacted(from, victim, hit, by, uint32_t(hurt), me == by || me == hurt);
}

bool OnPropContact(uint32_t from, uint32_t victim, uint32_t hit, int by) {
  uint32_t hash = 0;
  float place[3];
  if (!world_sync::PropPlacement(victim, hash, place)) return true;  // unknown: as each PC sees it
  // Only the host breaks things: a guest tells it of its own player's hits.
  return Contacted(from, victim, hit, by, victim, !net::IsHost() && by == net::LocalSlot());
}

EnemyHit OnEnemyContact(uint32_t from, uint32_t victim, uint32_t hit, int by) {
  if (g_making) return EnemyHit::kWhole;  // our own message
  const int me = net::LocalSlot();
  if (by < 0 || by >= 4 || (net::IsHost() && by == me)) return EnemyHit::kPlain;
  if (!from) return EnemyHit::kPlain;
  const bool shot = from != more_players::TitanOfPlayer(by) && from != more_players::CharacterOfPlayer(by);
  const uint32_t id = world_sync::NetIdOfActor(victim);
  if (!id || (!shot && (!g_contact || g_contact->actor != from))) {
    return EnemyHit::kPlain;
  }
  if (!net::IsHost() && by != me) return EnemyHit::kPlain;  // another guest's: they tell the host
  if (!Contacted(from, victim, hit, by, victim, !net::IsHost(), shot)) return EnemyHit::kDrop;
  if (!shot && g_contact->report) g_contact->r.enemy = id;
  return EnemyHit::kWhole;
}

WholeHitScope::WholeHitScope() { ++g_whole; }
WholeHitScope::~WholeHitScope() { --g_whole; }
bool WholeHit() { return g_whole > 0; }

// Every damager that has a message is remembered with its body.
void NoteDamager(uint32_t damager, uint32_t body) {
  if (damager - body < 0x10000 || !DamagerOf(damager, body)) return;  // (inside the body: AnyDamager finds it)
  std::vector<uint32_t>& known = g_damagers[body];
  if (std::find(known.begin(), known.end(), damager) != known.end()) return;
  std::erase_if(known, [&](uint32_t d) { return !DamagerOf(d, body); });
  known.push_back(damager);
}

void OnReceive(const uint8_t* data, size_t size, bool is_host) {
  if (size < kBytes || data[1] >= 4 || data[3] >= 4) return;
  const bool prop = data[2] == kProp, enemy = data[2] == kEnemy;
  if (!prop && !enemy && data[2] >= 4) return;
  if ((prop || enemy) && !is_host) return;  // for the host only
  if (is_host && !prop && !enemy) BroadcastFromHost(data, size, true);  // the other guests (the sender skips its own)
  if (int(data[3]) == net::LocalSlot() || Get32(data + 5) != world_sync::Epoch()) return;
  if (data[3] != data[1] && (prop || enemy || data[3] != data[2])) return;
  Report r;
  r.by = data[1], r.hurt = data[2];
  if (enemy) {
    r.enemy = Get32(data + 66);
    r.hurt = world_sync::ActorOfNetId(r.enemy);
    if (r.hurt < kPropBase) return;  // gone on the host meanwhile
  }
  if (prop) {
    const float place[3] = {AsFloat(Get32(data + 70)), AsFloat(Get32(data + 74)), AsFloat(Get32(data + 78))};
    r.hurt = world_sync::ActorOfPlacement(Get32(data + 66), place);
    if (r.hurt < kPropBase) {
      if (net::DebugTraceOn()) REXLOG_INFO("OnlineTrace: hit P{} -> a prop that isn't loaded here", r.by + 1);
      return;
    }
  }
  r.by_rides = data[4] & 1, r.hurt_rides = data[4] & 2;
  r.damager = Get32(data + 9);
  if (r.damager >= 0x10000 || (r.damager & 3)) return;
  for (int i = 0; i < 10; ++i) r.words[i] = Get32(data + 13 + 4 * i);
  for (int i = 0; i < 3; ++i) {
    r.at[i] = AsFloat(Get32(data + 53 + 4 * i));
    if (!std::isfinite(r.at[i]) || std::fabs(r.at[i]) > 10.0f) r.at[i] = i == 1 ? 1.0f : 0.0f;
  }
  r.flags = data[65];
  std::lock_guard lock(g_mutex);
  g_inbox.emplace_back(r, data[3] == data[1] ? kFromAttacker : kFromDefender);
}

void Tick(PPCContext& ctx, uint8_t* base) {
  std::vector<std::pair<Report, Source>> in;
  {
    std::lock_guard lock(g_mutex);
    in.swap(g_inbox);
  }
  if (!more_players::InPlay() || more_players::Loading()) return;
  for (auto& [r, source] : in) {
    bool fresh = false;
    Hit& h = Find(r.by, r.hurt, source, fresh);
    if (fresh) h.report = r;
  }
  const auto now = Clock::now();
  for (size_t i = 0; i < g_hits.size(); ++i) {  // (a hit made may add to the list)
    if (g_hits[i].done || now - g_hits[i].when < kWaitForOwn) continue;
    g_hits[i].done = true;
    const Report r = g_hits[i].report;
    Make(ctx, base, r);
  }
}

void Reset() {
  {
    std::lock_guard lock(g_mutex);
    g_inbox.clear();
  }
  g_hits.clear();
  g_drop_until.clear();
  g_damagers.clear();
}

std::string DebugStatus() {
  return fmt::format("hit_sync: own contacts {} (+ {} after a report) | made from reports {} | late contacts dropped {}",
                     g_own, g_matched, g_made, g_late);
}

}  // namespace net::hit_sync

// -----------------------------------------------------------------------------
// The game's functions
// -----------------------------------------------------------------------------

// A damager's messages; 9 = its body part touches something. The contact is
// reported once the game is through with it (then the touching spot is known).
extern "C" REX_FUNC(sub_82137CF0) {
  using namespace net::hit_sync;
  if (!net::Active() || g_making) {
    __imp__sub_82137CF0(ctx, base);
    return;
  }
  Contact contact;
  contact.damager = ctx.r3.u32, contact.actor = ctx.r4.u32;
  NoteDamager(contact.damager, contact.actor);
  Contact* const outer = g_contact;
  g_contact = &contact;
  __imp__sub_82137CF0(ctx, base);
  g_contact = outer;
  if (contact.report) Send(contact.r);
}

// Where two surfaces touch: asked by the flash of a hit (sub_82138C48). Ours
// have no surfaces: the spot the report names.
extern "C" REX_FUNC(sub_82250DA8) {
  using namespace net::hit_sync;
  const uint32_t out = ctx.r3.u32;
  if (g_place_forced) {
    for (int i = 0; i < 3; ++i) Write32(out + 4 * uint32_t(i), AsWord(g_place[i]));
    return;  // r3 = out, as the original
  }
  __imp__sub_82250DA8(ctx, base);
  float body[3];
  if (g_contact && g_contact->report && Ok(out, 12) && PlaceOf(g_contact->victim, body)) {
    for (int i = 0; i < 3; ++i) g_contact->r.at[i] = AsFloat(Read32(out + 4 * uint32_t(i))) - body[i];
  }
}
