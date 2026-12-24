// =============================================================================
// net/objective_sync.h -- online: the host's level scripts decide, the guests'
// copies of the same scripts follow them step by step (2026-12-24)
// =============================================================================
//
// THE PROBLEM: every PC runs the level's scripts itself (what a script is:
// world/objective_steps.h). Their questions ("is one enemy of this group
// left?", "is a player in this volume?", "is this flag set?") are answered
// from that PC's own world. One different answer and a guest's script stays
// behind for good: in the fight after a cutscene the host's script went on to
// its second wave while the guest's still waited at step 11, so the guest
// never got those enemies, and the level couldn't be finished there.
//
// THE RULE NOW (sessions only; offline nothing changes):
//   * The host's scripts run as they always did. After each frame the host
//     sends where every script stands that moved: the step it waits at, how
//     often it has been restarted (its "round"), and which way each IF went.
//   * A guest's script is one of three kinds, by the steps it is made of:
//       FOLLOW   scripts that spawn enemies: a question is answered yes when
//                the host's script is past it, no while it is not. The guest
//                never decides one itself.
//       CATCH UP scripts that change the shared world (flags, barriers,
//                props, cutscenes), and since 2026-12-24 the STORY's: missions,
//                parts to collect, villagers' quests, upgrades, also when they
//                show a hint on the way, as long as they run once. The guest
//                answers for itself, as before, but a question the host is
//                already past is a yes. So such a script can be early, never
//                stuck behind.
//       OWN      everything personal (tutorials, hints, side prompts, dig
//                spots, save totems, exits, checkpoints, challenge menus):
//                not touched. They are per player on purpose.
//   * WARPS ("whoever walks in here: everybody goes there") are OWN scripts,
//     but the PC whose player walked in tells the others, and theirs take the
//     same step (WarpStarts).
//   * ACTIONS are never skipped: a guest that is behind runs the same steps in
//     the same order through the game's own code, only faster. Two exceptions:
//     a spawn whose enemy is already dead on the host, and the rest of a round
//     the host itself left by a restart.
//   * A question that DOES something while it is asked (plays a cutscene,
//     fades the screen, runs a timer or a menu) is always asked for real.
//
// POSITION of a step = its number in the script, counted once through the
// chain with an IF's two branches after the IF itself (IndexOf). The same on
// every PC; memory addresses are not.
// =============================================================================
#pragma once

#include <cstddef>
#include <cstdint>
#include <string>
#include <unordered_set>

struct PPCContext;

namespace net::objective_sync {

// Host -> guests (reliable): [0] 44, [1..4] u32 LE area epoch, [5] count, then
// count x 23 bytes: script name (8, as two u32 LE), round u16, step u16
// (0xFFFF = finished), last step of the round before u16, flags u8 (1 = it was
// already finished when the level loaded), IF choices u32 (2 bits per IF: 1 =
// then, 2 = else), those of the round before u32.
constexpr uint8_t kMsgObjective = 44;
void OnReceive(const uint8_t* data, size_t size);
// Any PC -> host -> everybody (reliable): [1] whose (player slot), [2..9] the
// script's name (two u32 LE), [10..13] area epoch: this script's warp begins.
constexpr uint8_t kMsgWarp = 55;
void OnWarp(const uint8_t* data, size_t size, bool is_host);
// The warp step `step` of `objective` begins on this PC (victory_scenes.cpp owns
// the step's override). True = a warp for everybody, said to the others.
bool WarpStarts(uint32_t objective, uint32_t step);
// The lasting level flags the story's scripts of this level set (progress_sync.h).
const std::unordered_set<uint32_t>& StoryFlags();

// The objective runner sub_82281CC8 (players/more_players.cpp owns the
// override), r3 = the script, f1 = the frame's time. True = done here (a
// guest's script that follows the host's); false = run the original.
bool Run(PPCContext& ctx, uint8_t* base);
// After the original ran it: the host notes where it stands now.
void AfterRun(uint32_t objective);
// Around a restart (sub_82281F80, players/split_screen.cpp owns the
// override): `step` = the step that asked for it, when it is the script's own
// restart step (else 0).
void BeforeRestart(uint32_t objective, uint32_t step);
void AfterRestart(uint32_t objective);
// Are we restarting this script because the host's was? (Then the co-op rule
// "not under a player" doesn't apply: the host already decided.)
bool Mirroring();

// Once a frame, game main thread: host = send what moved, guest = scripts
// that ended here but were restarted there.
void Tick(PPCContext& ctx, uint8_t* base);

// Areas: as wave_sync / world_sync (messages for the announced next area are
// kept until this PC gets there).
void ExpectArea(uint32_t epoch);
void Reset(uint32_t epoch);
// A guest came in while the level runs: everything is sent again.
void SendAll();

// A step's place in its script: {name, number}, {0, 0} = none.
struct Place {
  uint64_t name = 0;
  uint32_t index = 0;
};
Place PlaceOf(uint8_t* base, uint32_t objective, uint32_t step);
// The round a script is in on this PC (wave_sync: whose spawn is this?).
uint32_t RoundOf(uint32_t objective);

std::string DebugStatus();

}  // namespace net::objective_sync
