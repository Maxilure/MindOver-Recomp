// =============================================================================
// net/cutscene_sync.h -- online: a cutscene or movie is skipped only when
// EVERY player has voted to skip it (2026-12-18, written from scratch): a
// skip vote keeps everyone watching the same scene together.
// =============================================================================
//
// THE GAME'S OWN SKIP (read with xexdis; nothing of it changes):
//   * 3D CUTSCENE (front end states 517..729, the per-level nis_* / cam_*
//     states): the playing step sub_82242D50 asks the front end's
//     IsButtonPressed (sub_822652B0, "anyone") two questions:
//       - return address 0x82242E98, button 36 (START): asked only while the
//         Skip prompt is HIDDEN (and the scene is skippable); yes = show it;
//       - return address 0x82242E1C, button 1 (A): asked while the prompt
//         SHOWS; yes = the step's skip (its own fade out and in).
//   * MOVIE in a level (front end 492 MoviePlaying): CMoviePlayerBehaviour's
//     Update (sub_82187EF0) asks sub_82274BE8 (input list, map 2 MOVIE,
//     event) every frame: return 0x82188028 = event 36 (START: shows / hides
//     the prompt), 0x82188040 = event 12 (yes while the prompt shows = stop).
//   The prompt is page InGame_MovieSkip, text "Skip" (both kinds).
//
// THE VOTE (online only):
//   * a player's own A on the Skip prompt = THEIR VOTE: sent to every PC
//     (kMsgSkipVote, host relays), never a skip by itself;
//   * every PC counts the votes of everyone in the session (each PC = one
//     player) and answers the game's skip question "yes" only once all have
//     voted: every PC skips within a frame or two of the others;
//   * while a vote is open the prompt stays up on every screen (the START
//     question answered yes whenever it is hidden) and reads
//     "Skip (A) 1/3": who still has to press can see it;
//   * a scene that ends (skipped or played out) clears that PC's votes and
//     tells the others; a PC that leaves the session stops counting;
//   * other PCs' controllers are muted on this PC during a cutscene or movie
//     (their copies aren't driven there anyway), so "A pressed" = this PC's
//     own player.
//   One player alone in a session: their A skips at once, as offline.
//   Debug: debug_online_trace logs every vote ("Skip vote: ...").
// =============================================================================
#pragma once

#include <cstddef>
#include <cstdint>

#include <rex/ppc/context.h>

namespace net::cutscene_sync {

// Any -> host -> all (reliable): [0] type, [1] player slot, [2] what they
// vote to skip (0 = nothing any more, 1 = a 3D cutscene, 2 = a movie), [3] 0.
constexpr uint8_t kMsgSkipVote = 39;
constexpr size_t kVoteSize = 4;
void OnReceive(const uint8_t* data, size_t size);

// The 3D cutscene's two questions (return addresses in sub_82242D50).
constexpr uint32_t kSceneStartAsk = 0x82242E98, kSceneSkipAsk = 0x82242E1C;

// Is this question (return address + button / event) one of the four skip
// questions above, asked in a session?
bool Asks(uint32_t lr, uint32_t button);
// The answer to it: `local` = the game's own answer (this PC's buttons).
bool Answer(PPCContext& ctx, uint8_t* base, uint32_t lr, uint32_t button, bool local);

// In a 3D cutscene or a level's movie right now (other PCs' buttons muted).
bool InCutsceneOrMovie();

// Once a frame from the game's main thread (session_sync TickFrame): a scene
// that ended clears the votes, the prompt text gets its own string back.
void Tick(PPCContext& ctx, uint8_t* base);

// A vote is open (someone voted) for a 3D cutscene (scene) or a movie: the
// game's prompt timer is kept up meanwhile (2 s, then hidden: it blinked off
// between our re-shows): 3D = the step object +420 (sub_82242D50 below),
// movie = CMoviePlayerBehaviour +52 (input/movie_skip.cpp).
bool VoteOpen(bool scene);

// "votes 1/3 (scene)" for the `online` console line.
const char* Describe();

}  // namespace net::cutscene_sync
