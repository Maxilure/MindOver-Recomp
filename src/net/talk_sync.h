// =============================================================================
// net/talk_sync.h -- online: talking to a villager holds only the talker
// =============================================================================
//
// A story talk (gameplay/talk_skip.h explains how the game runs one) starts
// with the step CActionLockController (vtable 0x8203FA54), which locks EVERY
// player's controller (sub_822746A0: +1 on each controller's lock counter
// +0x204; the unlock step takes 1 off again). On one couch that is fine.
// Online the "use" is replayed on every PC (session_sync kMsgWorldInteract) so
// that the story moves on for everyone, and the lock came with it: one player
// talking froze all the others, wherever they were.
//
// ONLINE (the lock itself: gameplay/talk_skip.cpp, ONLY THE TALKER IS HELD,
// shared with split screen):
//   * only the TALKER is held: on their own PC exactly as offline, and their
//     copy on the other PCs too (it follows its owner's stick). Everybody else
//     keeps playing, on every PC;
//   * the conversation itself still runs on every PC: the voice is heard, and
//     every later step (rewards, story flags, gates) happens there as before;
//   * a line of one conversation doesn't silence another player's (the step
//     that makes a villager speak fades all speech out first);
//   * the talker's "Skip" ends that line on every PC (kMsgTalkSkip):
//     else a gate would open 20 s later on the others' screens;
//   * a partner coming into the villagers' area doesn't break it off (the
//     area's script restarts the villagers' ones: split_screen.cpp);
//   * a level exit waits until the story talk is over (session_sync's rule for
//     open menus): leaving takes everybody along, which the original's lock
//     made impossible in the middle of a talk.
// Only the locks of villager talks are changed; every other lock (cutscenes,
// scripted moments) keeps holding everyone.
// =============================================================================
#pragma once

#include <cstddef>
#include <cstdint>

#include <rex/ppc/context.h>

namespace net::talk_sync {

// Talker -> host -> all (reliable): [0] type, [1] player, [2..5] the
// name hash of the villager who began the talk (little-endian; the same on every
// PC), [6] which line of it (1 = the first).
constexpr uint8_t kMsgTalkSkip = 41;
constexpr size_t kSkipSize = 7;
void OnReceive(const uint8_t* data, size_t size);  // any thread

// Once a frame, main thread (session_sync TickFrame).
void Tick(PPCContext& ctx, uint8_t* base);

// Who is in a story talk right now (0-3), -1 = nobody. Any thread.
int StoryTalker();

}  // namespace net::talk_sync
