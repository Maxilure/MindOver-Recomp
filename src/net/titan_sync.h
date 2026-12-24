// =============================================================================
// net/titan_sync.h -- ONLINE TITANS: THE OWNER SAYS WHAT HAPPENED (2026-11-28)
//
// History: first the owner's accepted RB / B presses were replayed (each copy
// decided what they meant: the same B got off on one PC and jacked on
// another); then (2026-11-27) the owner announced its STATE by titan net id
// and the copies were stepped toward it. That second version failed with
// titans that have NO net id (one ridden since a save load never was an enemy
// entity: "pocket yes (id 0)"): the copy couldn't match, fell back to "get
// off", whose B question JACKED a knocked-out titan nearby, the repair fought
// that, unlinked the rider mid-animation and the guest crashed (read of 0x34
// in sub_820CD6B8 under sub_8212EE90). 2026-11-28 two-PC test, reproducible.
//
// THE ORIGINAL (single-player watch of 0x825B0020 ridden + 0x825B0028 pocket):
// one RB with a titan pocketed = ONE swap, ridden and pocket trade places in
// one frame (sometimes with one frame of "nothing ridden" between). The
// pocket is a two-place stack shared by everyone (0x825A5474 / 0x825A5480):
// pocket = sub_8216DAC0 -> sub_8216D508 -> sub_8216D1D0 (pushes, sets +32);
// take out = sub_8216DB00 -> sub_8216D668 -> sub_8216D548 -> sub_8216D6B0
// (takes the older entry). The swap script does both, then mounts Crash.
//
// NOW: the owner's PC watches its own ridden / pocket values; once they held
// 2 frames (the original's 1-frame in-between doesn't count) it names WHAT
// HAPPENED, as steps: POCKET, TAKE OUT, SWAP, GET OFF, MOUNT <titan id> (a
// jack; jacking while riding = POCKET then MOUNT). Every other PC replays each
// step through the game's own question for it, checks the result, in order:
//   * POCKET / SWAP = the copy's RB-riding question answered yes once (ENEMY
//     map 6 / event 37); the game pockets with an empty pocket, swaps with a
//     full one, exactly as the owner's did (the shared pocket matches);
//   * TAKE OUT = the RB-on-foot question (PLAYER map 5 / event 14);
//   * GET OFF = the titan's own dismount question (lost_controller's
//     CheckInputEvent hook). A copy NEVER picks a titan to jack
//     (CheckOpportunity sub_82157058 answers "none" for other PCs' players),
//     so that B can only mean get off;
//   * MOUNT = the game's own mount of our copy of that titan (only titans
//     that were enemies have ids, and those are exactly the jacked ones).
// A step whose start doesn't fit (riding where the owner was on foot...) is
// skipped and logged; one that shows no result in 3 s is dropped. Then the
// LATE CHECK compares riding / not riding and pocket full / empty (never ids)
// after 4 s quiet and makes one step to fix it. session_sync's old titan
// repair (spawning copies, forced unlinks) stays off while this is on.
// Always on online (switch online_titan_events removed 2026-12-18).
// =============================================================================
#pragma once

#include <cstddef>
#include <cstdint>

#include <rex/cvar.h>


struct PPCContext;

namespace net::titan_sync {

// Owner -> Host -> others (reliable, in the fight-tree states' queue):
// [0] 19, [1] slot, [2..5] u32 LE ridden titan's host net id (0 = none / not a
// synced entity), [6..9] u32 LE pocketed titan's net id (0 = empty / unknown),
// [10] bit 0 rides a titan, bit 1 the pocket holds one, [11..14] u32 LE seq,
// [15] the step (0 none = state only, 1 pocket, 2 take out, 3 swap, 4 get off,
// 5 mount), [16..19] u32 LE the mounted titan's net id (mount), or of the one
// left behind (get off, from the host's own player), [20..23] / [24..27] f32 LE
// the pocketed titan's health and its maximum (0 / 0 = none).
constexpr uint8_t kMsgTitan = 19;
constexpr size_t kTitanSize = 28;

// WHICH TITAN WAS LEFT (2026-12-24 playtest: jacking, getting off, then jacking
// again did nothing on the other screen for several seconds). A titan somebody
// got off is an enemy again, and each PC had to find out by its name and place
// which of the others' enemies it was. A jacked titan's name is not the one it
// had before, and one that was spawned, pocketed or came with the save has
// another name on every PC: the guest's stood there linked to nothing, and the
// next jack named no titan, so the host made the rider a SECOND one next to the
// first. Now "player 2's get off number 57" IS the link: the host tells the
// number of the titan its copy of that player got off, and every other PC gives
// it to the one that player got off there (world_sync LinkLeftTitan).
// Host -> guests (reliable): [1] player, [2..5] the get off's seq (kMsgTitan
// [11..14]), [6..9] the titan's net id.
constexpr uint8_t kMsgTitanLeft = 51;
constexpr size_t kTitanLeftSize = 10;
// THE POCKETED TITAN'S HEALTH (same playtest: nearly dead on one screen, full on
// the other, all session). The pocket is one for everybody and what is in it
// changes only when somebody puts it there: the pocketing player's PC says the
// health it had (kMsgTitan), the host passes it on.
// Host -> guests: [1..4] f32 health, [5..8] f32 maximum.
constexpr uint8_t kMsgPocketHealth = 52;
constexpr size_t kPocketHealthSize = 9;
// A LEFT TITAN'S COUNTDOWN (same playtest: a guest caught up with a titan they
// had left and jacked it in time, on their screen; on the host's its time ran
// out a moment earlier: it died there, dropped its mojo, and the guest got a
// second one made for them). In the original a titan its rider left lives 7
// more seconds (its fight tree's "ExitWhenTimeUp"), then dies. Every PC counted
// for itself while the titan wasn't linked, and the host's count, the one that
// is followed, knew nothing of a jack still on its way over the network.
// Now only the host counts, and it dies last:
//   * a guest's B at a titan is told at once (kMsgTitanJacking), long before the
//     jump ends in the saddle: the host's titan waits for that player;
//   * when the time is up the host first says so (kMsgTitanTimeUp): from then on
//     nobody else can start a jack on it. It dies one round trip later, when
//     every B pressed before that word must have arrived.
// Guest -> host: [1] slot, [2..5] the titan's net id.
constexpr uint8_t kMsgTitanJacking = 53;
constexpr size_t kTitanJackingSize = 6;
// Host -> guests: [1..4] the titan's net id.
constexpr uint8_t kMsgTitanTimeUp = 54;
constexpr size_t kTitanTimeUpSize = 5;
// Our player pressed B at this titan (session_sync's CheckInputEvent hook).
void NoteOurJack(uint32_t titan);
// That titan's time is up, its fight tree says: true = not yet (see above).
bool HoldTimeUp(uint32_t titan);

bool On();
// Game thread, once per frame (session_sync TickFrame).
void Tick(PPCContext& ctx, uint8_t* base);
// Network side: an owner's announcement.
void OnReceive(const uint8_t* data, size_t size);
void OnHostWord(const uint8_t* data, size_t size);  // kMsgTitanLeft, kMsgPocketHealth, kMsgTitanTimeUp
void OnGuestJack(const uint8_t* data, size_t size);  // host: kMsgTitanJacking
// Matching player p's titans right now (a change in the last 1.5 s, or a step
// under way): session_sync's repair keeps its hands off.
bool Busy(int p);
// Player p's PC left / new session.
void Forget(int p);
void Reset();
// Another PC's player (their Crash copy here): never picks a titan to jack.
bool IsOtherPcsPlayer(uint32_t actor);

}  // namespace net::titan_sync
