// =============================================================================
// gameplay/talk_skip.h -- skip a conversation with a villager (findings/74)
// =============================================================================
//
// Villagers (Coco, the Ratcicles of Ratcicle Kingdom, ...) speak when a player
// uses them: the player stands still until the line is over, every time. The
// original has a "Skip" for movies and cutscenes, none for these.
//
// HOW THE GAME DOES A CONVERSATION. It is an OBJECTIVE of the level: a chain
// of steps run one after the other by sub_82281CC8 (each frame: slot 1 "may
// I go on?", then slot 2 "do it"). Two of them matter here:
//   * CActionPlayVillagerDialog (vtable 0x8203FC10, do = sub_82297260): fades
//     out whoever still speaks, then hands the line to the villager;
//   * CRequirementIsVillagerDialogComplete (vtable 0x82040E58, ask =
//     sub_822A2688): asks the villager every frame "still speaking?" and lets
//     the chain go on once the answer is no.
// The villager's CSoundDialogueBehaviour (Update sub_8222CD80) tells its own
// character "the line is over" when its list of playing sounds is empty.
// A story talk also LOCKS the controllers (CActionLockController, before the
// line); the short remark a villager repeats later doesn't: the player walks
// on, so there is nothing to skip and no prompt (the button stays Jump).
//
// OURS: while that question is being asked, the game's own "Skip" prompt (the
// cutscenes' screen InGame_MovieSkip) is on screen, and its button (A; Jump on
// the keyboard) from the player who is talking FADES THE LINE OUT, with the
// call the game itself uses (sub_822DD8F0, 200 ms). Nothing else is touched:
// the villager notices its line is over by itself, and the chain goes on
// through every later step (giving the player's controls back, rewards,
// story flags) exactly as if the line had been heard to its end.
// ONE PRESS = ONE LINE: in a conversation of several lines the next villager
// has their say, with a Skip of its own. Pressing again and again is safe: a
// press counts from 0.3 s after a line began, never between two lines.
//
// SPLIT SCREEN (and online): only the talker is held, the others play on; a
// level exit waits until the talk is over; the prompt is in the talker's view.
// Without split screen the original's way stays: everybody is held.
//
// WITH PARTNERS, also: one conversation at a time. While a villager speaks, no
// other villager can be used (no button either) by any player. While Aku Aku
// gives a hint no villager can be used at all, alone too.
//
// Switch: skip_conversations (Options -> Gameplay). Trace: debug_talk_trace.
// =============================================================================
#pragma once

#include <chrono>
#include <cstdint>

struct PPCContext;

namespace talk_skip {

// Once per front-end frame (main thread): the prompt, the button.
void FrontEndFrame(PPCContext& ctx, uint8_t* base);

// A conversation's line is being waited for right now (of another objective
// than `but_not`).
bool Talking(uint32_t but_not = 0);
// Does this trigger volume's script (r3 = the requirement) take everybody to another place?
bool VolumeIsADoor(uint8_t* base, uint32_t requirement);

// ONLINE PLAY plugs in here (a build without it never calls SetSession):
// partners' conversations play on this PC too.
struct Session {
  int (*last_user)();  // the player (0-3) who last used something, on any PC
  std::chrono::steady_clock::time_point (*last_use)();
  bool (*mine)(int player);                       // do they play on this PC?
  // Our player skipped line number `line` (1 = the first) of the talk that this villager began.
  void (*skipped)(int player, uint32_t name, int line);
  void (*line)(uint32_t objective, bool before);  // around "speak": before, after
};
// Online: this script has a player in a story talk, so other scripts must not
// restart it (players/split_screen.cpp asks). The same in split
// screen. On one shared picture everybody is held: always false.
bool KeepsRunning(uint32_t objective);
// A story talk holds its talker (or, on one shared picture, everyone): from the
// game's lock to its unlock, a pause in between included. Options -> Gameplay
// greys out Split Screen meanwhile: it decides who is held.
bool HoldsPlayers();
// A conversation is on: its "Skip" is on screen or may come (the subtitles
// keep clear of it, subtitles/subtitles.cpp). Any thread.
bool InConversation();
// Who is in a story talk that holds only them (0-3), -1 = nobody.
int StoryTalker();
// Split screen: the player whose view this page (the Skip prompt) belongs in,
// -1 = not ours / not split (ui/hud_hide.cpp asks at every page drawn).
int PromptView(uint32_t page);
void SetSession(const Session* session);  // nullptr = offline
// A partner skipped that line of theirs: here too (one already over here stays
// so; one still to come isn't spoken). False = their talk isn't playing here.
bool SkipPartners(int player, uint32_t name, int line);

}  // namespace talk_skip
