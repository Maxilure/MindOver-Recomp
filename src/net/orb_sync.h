// =============================================================================
// net/orb_sync.h -- online: the same mojo (and health) on every screen
// (2026-12-24)
// =============================================================================
//
// THE PROBLEM (report: "mojo usually isn't picked up on the other player's
// screen; something breaks and only one player sees its mojo"). Three causes,
// all measured with two PCs side by side:
//
//  1. EVERY PC ROLLED ITS OWN DICE. What a crate, plant or enemy leaves
//     behind is decided by its CHeuristicSpawnerBehaviour (message 0x35 ->
//     sub_82148300): how many, small or large, health or mojo (by the
//     player's health), from the game's random numbers; and each orb flies
//     off in a random direction (sub_82168270). One plant: 8 orbs on the
//     host, 7 on the guest, of other kinds, lying elsewhere.
//  2. A PICKUP WAS MATCHED BY PLACE. "A partner took an orb of this kind
//     here" removed EVERY orb of the kind within 3 units (one pickup wiped
//     four orbs on the other screen), kept removing new ones there for 5 s
//     (a crate broken next to it dropped nothing), and missed the orbs that
//     lay elsewhere (they stayed until they faded).
//  3. A PARTNER'S COPY RESERVED ORBS. A copy walking near an orb became its
//     collector (CCollectableBehaviour +0x24) and was then refused; an orb
//     with a collector can't be collected by anybody else, so if the partner
//     never took it on their own PC, it lay there for nobody.
//
// THE RULE NOW (sessions only; offline nothing changes):
//   * ONE ROLL. The host's spawner decides and tells the guests (kMsgDrop):
//     which of the spawner's kinds, how many. A guest's spawner waits for
//     that decision (some ms) and drops exactly this. Every drop has a number;
//     orb k of drop n is thrown with random numbers made from (n, k), so it
//     flies the same way everywhere, whatever the frame rate.
//   * A PICKUP NAMES ITS ORB: (n, k). On the other PCs exactly that orb flies
//     to the partner's copy and is gone; nothing is counted there (the
//     collector's own PC counts, the shared numbers are sent as before).
//     Orbs that belong to no drop (placed in the level, given by a script):
//     the nearest one of the kind, one per pickup.
//   * A partner's copy attracts nothing (sub_82131838 isn't answered for it).
//
// WHAT THE CLASSES DO (Radical's names):
//   CHeuristicSpawnerBehaviour (vtable 0x8202E960 area; +0xA4 its actor):
//     configured kinds from +0x1C, 8 bytes each (name handle, min, max);
//     the decision = 6 requests at +0x74, 8 bytes each (name handle, s16,
//     s16 count); +0xB4 bit 0x80 = done; +0xB0 = "tell me when you're done".
//     Queue 0x82506730 (16), drained by sub_82148990 a few orbs per frame.
//   Collectable (the script side): +200 state (1 thrown, 2 landing, 3 lying,
//     4 flying to its collector, 5 to the HUD, 6 fading, 0 gone), +0xB4 its
//     CCollectableBehaviour: +0x20 kind << 24 | amount, +0x24 collector.
// =============================================================================
#pragma once

#include <cstddef>
#include <cstdint>
#include <string>

struct PPCContext;

namespace net::orb_sync {

// Host -> guests (reliable): [1] drop number u32, [5] area epoch u32, [9] net
// id of what broke / died u32 (0 = none), [13] its name hash u32, [17] its
// place 3 x f32, [29] 6 x (kind index u8, count u8). All little-endian.
constexpr uint8_t kMsgDrop = 47;
// The collecting PC -> host -> everybody (reliable): [1] whose (player slot),
// [2] drop number u32 (0 = no drop's), [6] orb u16, [8] kind << 24 |
// amount u32, [12] place 3 x f32, [24] area epoch u32, [28] the sender's slot (a mask collects
// for the Crash carrying it: then not the same player).
constexpr uint8_t kMsgOrbTaken = 48;

void OnReceive(const uint8_t* data, size_t size, bool is_host);
// Once a frame while online, game main thread.
void Tick(PPCContext& ctx, uint8_t* base);
void Reset();
std::string DebugStatus();  // a line of the console's `online`
std::string OrbList();      // `online orbs`: every orb in the world here (tests)

}  // namespace net::orb_sync
