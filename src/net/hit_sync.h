// =============================================================================
// net/hit_sync.h -- online: one player's punch on another is seen, heard and
// felt on every PC (2026-12-24; docs/findings/72-online-synchronization.md)
// =============================================================================
//
// BEFORE: only the DEFENDER's PC ran the game's hit routine; every other PC
// threw the contact away, so that nobody loses health twice. But the white
// flash and the punch sound come out of that same routine: on the attacker's
// own screen a punch landed without either. And where only one of the two PCs
// saw the fist touch (their copies never stand to the inch where the owner
// does), the punch landed on one screen and missed on the other.
//
// NOW:
//   * A contact with another PC's player runs the hit routine for SHOW
//     (net::ShownHitScope, state_sync.h): flash and sound, no health.
//   * The attacker's PC and the defender's PC each REPORT the contacts they
//     see (kMsgHit). A PC matches a report with the contact it saw itself; one
//     that saw none within kWaitForOwn makes the hit from the report: for real
//     on the defender's PC, for show on the others. A contact of its own that
//     comes later than that is then the same hit and is dropped.
//   So a punch counts when either of the two PCs saw it land, and once.
//
// The game's parts (all found by reading the code around the two calls):
//   CDamagerBehaviour (vtable 0x8202D6EC) message 9 "touching" sub_82137CF0
//     +0x24 its HIT: +0x14 who, +0x18 their place, +0x24/+0x28 the attack's
//     names, +0x2C the flash's name (8 bytes), +0x34 its size, +0x38 strength,
//     +0x3C damage, +0x40 push, +0x58 kind, +0x5C second strength, +0x60
//     flags, +0x64 whom it has hit already (16; end pointer +0xA4)
//   -> message 12 / 0 to the victim (sub_82132FF8, gameplay/game_mods.cpp)
//   -> sub_82138C48 = the flash and the sounds, at the spot sub_82250DA8 works
//      out from the two surfaces.
//   The game keeps ONE spare hit (0x8259AD5C, in use: 0x8259AD60) for messages
//   made without a damager: ours are made with it.
// BREAKABLE PROPS: the host decides what a hit does to them (findings/72 s.15),
// and a guest used to throw its own contacts with them away: no flash, no
// sound, and where the host's copy of the guest swung past, nothing broke at
// all. Now a guest shows the hit (game_mods.cpp) and reports its own player's;
// the host makes the ones it didn't see.
// ENEMIES: a guest sent the DAMAGE of its hits (kMsgDamageReq), and the host's
// copy of that guest made the rest of the hit there: the stagger, and the stun
// that wears a titan down until it can be jacked. Where that copy swung past,
// the titan lost health and nothing else. Now the guest reports such a hit
// whole, and the host counts it once: by its copy's contact or by the report.
// A SHOT (a mask's, a thrown block...) is an actor of its own with no damager in
// the player's body. On an enemy it is reported all the same, as made from the
// player's body at the spot the shot came from; on players and props each PC
// goes by its own contact.
// =============================================================================
#pragma once

#include <cstddef>
#include <cstdint>
#include <string>

struct PPCContext;

namespace net::hit_sync {

// Attacker's / defender's PC -> host -> all (reliable). Layout: hit_sync.cpp.
constexpr uint8_t kMsgHit = 50;
void OnReceive(const uint8_t* data, size_t size, bool is_host);

// game_mods.cpp, for a contact (message 12 / 0) between two players that will
// be handled here, for real or for show. false = it was made from a report
// already: drop it. `from` and `victim` = the two bodies, `hit` = the record.
bool OnContact(uint32_t from, uint32_t victim, uint32_t hit, int by, int hurt);

// The same for a breakable prop.
bool OnPropContact(uint32_t from, uint32_t victim, uint32_t hit, int by);

// The same for an enemy both PCs know (it has a net id). kPlain = not one for
// us (the host's own player's, another guest's here...): the old way.
enum class EnemyHit { kDrop, kWhole, kPlain };
EnemyHit OnEnemyContact(uint32_t from, uint32_t victim, uint32_t hit, int by);
// Around the game's handling of a kWhole hit: a guest sends no bare damage for it.
class WholeHitScope {
 public:
  WholeHitScope();
  ~WholeHitScope();
  WholeHitScope(const WholeHitScope&) = delete;
  WholeHitScope& operator=(const WholeHitScope&) = delete;
};
bool WholeHit();
void NoteDamager(uint32_t damager, uint32_t body);  // (the game function's wrapper, hit_sync.cpp)

void Tick(PPCContext& ctx, uint8_t* base);  // once a frame (session_sync)
void Reset();
std::string DebugStatus();  // one line for the console's `online`

}  // namespace net::hit_sync
