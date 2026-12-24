// =============================================================================
// net/progress_sync.h -- online: what the game remembers about the story is
// the same on every PC (2026-12-24)
// =============================================================================
//
// THE PROBLEM (a playtest: the host took the first capacitron at the bridge
// while the guest's mission still was "Talk to Coco"): the story lives in four lists of the
// running game (they are what a save file holds): which one-of-a-kind items
// were ever collected, yes / no stats, the level scripts' lasting flags, and
// the missions with their status. Every PC filled its own: an item one player
// picked up was never "collected" on the other PCs, and each script there that
// waits for exactly this waited for good.
//
// THE RULE NOW (sessions only; offline nothing changes):
//   * ONE-OF-A-KIND ITEMS and yes / no STATS: a new one on any PC is a new one
//     on all, at once. The level scripts there go on by themselves (mission,
//     counter, hint), as if the item had been taken on that PC.
//   * FLAGS and MISSIONS are set by the level scripts, which follow the host's
//     (objective_sync.h) and show what belongs to it. So a PC only takes them
//     from a partner when its own scripts haven't got there after 8 s of play:
//     a safety net, logged when it was needed.
//     Only the STORY's flags (objective_sync::StoryFlags): "I was told how
//     spinning works" stays each player's own.
//   * AN AREA CHANGE carries the host's four lists to everybody, taken over
//     while the screen loads, before the next level's scripts ask for them.
//
// WHERE THEY ARE (Ghidra, 2026-12-24; the save's sections, saveables at
// 0x825A5808, slot 3 = save, slot 2 = load):
//   statistics *(uber +0x60): +0x480 135 yes / no stats (u8); +0x508 the items
//     (u32 name hashes), +0x828 their end; add sub_822E1050(stats, &hash).
//   flags: 0x825A72D4 begin, 0x825A72D8 end, 0x825A72DC room; 8 bytes each:
//     name hash, then a byte: 0x80 = set, 0x40 = its start value, 0x20 = lasts
//     (saved). Find or add sub_822A0C90(&hash, start value, 1 = lasting).
//   missions: objective manager *(uber +0x44): +0x40 / +0x44 pointers, +0x50
//     the current one; a mission: +0x10 its 64-bit name, +0x24 its status.
//   moves: 0x82598348, 33 words, -1 = free.
// =============================================================================
#pragma once

#include <cstddef>
#include <cstdint>
#include <string>

struct PPCContext;

namespace net::progress_sync {

// Any PC -> host -> everybody (reliable): [1] whose (player slot), [2] 1 = the
// host's whole lists (an area change), [3] u32 LE area epoch, [7] count, then
// count x 10 bytes: kind u8 (Kind in the .cpp), key u64 LE, value u8.
constexpr uint8_t kMsgProgress = 56;
void OnReceive(const uint8_t* data, size_t size, bool is_host);

// Once a frame while online, game main thread (loading screens too).
void Tick(PPCContext& ctx, uint8_t* base);
// The session is over / another one starts.
void Reset();
std::string DebugStatus();  // a line of the console's `online`

}  // namespace net::progress_sync
