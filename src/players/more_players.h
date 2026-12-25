// =============================================================================
// players/more_players.h -- room for up to four local players (findings/26)
// =============================================================================
//
// WHAT: the game's drop-in co-op is for two. It keeps what each player is
// doing in small global tables with TWO entries, indexed by the player's
// number (0 = player 1, 1 = player 2). This module gives every one of those
// tables FOUR entries, so players 3 and 4 have their own, and creates players
// 3 and 4 the way the game creates player 2.
//
// THE TABLES and how each one gets four entries (addresses = guest):
//
//   0x8259B11C  u32 x2  co-op state (ECoOpPlayerState: 0 not joined, 1 mask,
//                        2 in game, 3 entering the mask, 4 invalid). 37 code
//                        sites, so it GROWS IN PLACE to 0x8259B12B; what sat
//                        there moves to our block (below):
//   0x8259B124  u8 x2   a per-player flag (digging, the turret, co-op)
//   0x8259B126  u8      a flag (getter/setter sub_822635E8/F8)
//   0x8259B127  u8      a flag (sub_82270608 sets it, sub_82270678 reads it)
//   0x8259B128  u32     a pointer (the co-op behaviours' script helpers)
//               -> 20 references redirected: tiny functions rewritten here,
//                  the rest by midasm hooks that point a register at our block.
//   0x824F3C30  u32 x2  starting state ([2, 0]): MOVES to our block (5 sites).
//   0x824F3C38  u32 x2  starting sub-state ([9, 9], 24 sites): GROWS IN PLACE
//                        to 0x824F3C47; 0x824F3C40 (no references) and the
//                        float 0x824F3C44 (sub_821AD970 reads + writes it,
//                        sub_821AE1A0 reads it) give way: the float moves.
//   front end +8524  s32 x2  each player's controller (+(2131 + p) * 4):
//                        only a getter/setter touch it -> players 3-4 here.
//   0x8259B1C0  u32 x2  each player's character (getter/setter): 3-4 here,
//                        Carbon Crash (0; player 2 becomes Coco, 9, later).
//   0x825A6280, 0x825A6A88  2 x 1028 bytes each: per-player lists read when
//                        spawning (count, then items; -1 = none): players
//                        3-4 get empty lists (2 midasm hooks in the spawn).
//   game object (0x825B0008) +16/+20 characters, +24/+28 JACKED TITANS, +108/+172
//                        carried-actor names (64 bytes): players 3-4's are in our
//                        block (midasm hooks on every "player < 2" read/write site,
//                        the tiny helpers rewritten; findings/26 s.10 and s.15).
//   sub_82234B58 = the "reset co-op" function that fills all of the above:
//                        rewritten for four players.
//
// SPAWNING: every level creates one CActionSpawnPlayer event per player
// (sub_82283670: allocate 92 bytes, construct with sub_8229C550, add to the
// level's list). After player 2's, players 3 and 4 get theirs: constructed AS
// player 2 (same character, spawn point, name) and then renumbered, with a
// name hash of their own (else the level has two actors of one name). Only
// with --local_players 3 or 4.
//
// The table moves are ALWAYS ON (from launch: a table can't change address
// halfway through a run); they change nothing for players 1 and 2. Only the
// extra spawns depend on --local_players.
//
// Masks (findings/26 s.12, s.15): up to three per Crash, the nearest Crash on
// foot as host, riders follow a host that turns into a mask, the host kept by
// player number across levels, "may I turn into a mask" for every player.
// Not done yet: the camera, the HUD, the aiming reticle table (0x8259AFAC: two
// per-player entries + one shared), titans carried into the next level for
// players 3-4.
// =============================================================================
#pragma once

#include <chrono>
#include <cstdint>

#include <rex/cvar.h>

REXCVAR_DECLARE(int32_t, local_players);

struct PPCContext;

namespace more_players {

// Moves the tables (copies their current values to the new places and
// clears the grown entries). Call once before the game's code runs
// (CrashMomApp::OnPreLaunchModule).
void Install();

// How many local players levels make room for (--local_players, 2-4).
int LocalPlayerCount();

// Counts the times a level made its players (spawn events for players 1-2
// created, sub_82283670): a level start, a reload, or the players' respawn
// after a Crash <-> Coco outfit pick. (outfits.cpp waits on it.)
uint32_t PlayerSetsMade();

// THE FOUR-PLAYER HUD LAYOUT (combo meters, the counter prompt's "Y"): the
// positions chosen for players 3-4 apply while player 3 or 4 is in the game
// (joined: mask or on foot), and for 10 s after the last of them left; with
// only players 1-2 for that long the game's own places come back. Call it
// every frame (the HUD update does); other callers just read it.
bool FourPlayerLayout();

// Every frame (the HUD update): a hidden Crash of a player not in the game
// that rides nobody (dropped where its host died) is parked as a mask on the
// nearest player on foot again (findings/26 s.45). 3-4 local players only.
void ReparkHiddenCrashes(PPCContext& ctx, uint8_t* base);

// Every frame (the HUD update): players 3-4 whose spawn was held at the level
// load (no controller, not in the game) get their Crash once a controller is
// assigned to them (more_players.cpp "PLAYERS 3-4 EXIST ONLY WITH A CONTROLLER").
void SpawnHeldPlayers(PPCContext& ctx, uint8_t* base);

// Is player p's Crash underground (a dig spot: the tree in its Digging nodes,
// more_players.cpp "SPLIT SCREEN: EVERYONE DIGS ALONE")? Game main thread.
bool Underground(int p);
// A player is taking a titan out of the pocket (their Crash entered Crash.bfig
// 517 in the last 4 s): the cheats' No AI leaves titans unfrozen meanwhile,
// else the summoned titan never finishes arriving and can't be ridden.
bool TakingTitanOut();
// The player whose Crash just dug in or out (its tree entered node 827 / 832
// within the last 100 ms), else -1: the dig spot's teleport (DO_TeleportPlayer,
// victory_scenes.cpp) runs in that same moment. Game main thread.
int RecentDigPlayer();
// Split screen's dig rules apply now (everyone digs alone, any number of
// diggers): split screen is on. Game main thread.
bool SplitDigRules();
// Everyone digs alone (the per-digger rules below the original's one shared
// "someone is underground" flag): split screen on, OR an online session (every
// PC has its own camera). Online, a dig spot only runs for THIS PC's player
// (DigSpotForThisPc): a partner's copy follows its owner's own dig.
bool DigAloneRules();
bool DigSpotForThisPc(int player);
// Is this level script (CObjective) a dig spot's?
bool IsDigObjective(uint32_t objective);
// The underground renderer's viewers (dig spots): its slot's position written
// (who digs there), and per split-screen view: hide every other player's dig
// from this view's draw, then put it back. Game main thread.
void NoteUndergroundViewer(uint32_t renderer, int slot, uint32_t position);
void HideOtherUndergroundViewers(int view_player);
void ShowUndergroundViewersAgain();
// Around the zone walk inside a view's draw: the renderer as it really is
// (every digger), then the view's swap again. Game main thread.
void SuspendViewerHiding();
void ResumeViewerHiding();
// One run of the zone walk as if only player w dug (the buried orbs' fade per
// view, split_screen.cpp), then the renderer as before. Game main thread.
void UndergroundViewersForFadeRun(int w);
void EndUndergroundFadeRun();
// Every frame (the HUD update): split screen just switched OFF while someone
// digs = the original's dig rule now (everyone else in game becomes a mask).
void DigWhenSplitEnds(PPCContext& ctx, uint8_t* base);
// Everybody is taken to another place (a door inside a level, a scene) while
// player p digs: up out of the ground first, standing (victory_scenes.cpp).
// False = p isn't underground, or it's another PC's player (their PC does it).
bool BringUpDigger(PPCContext& ctx, uint8_t* base, int p);

// Moves every mask riding player `from` (except `to` itself) onto player
// `to`, who must be on foot: detach from `from` + attach to `to`, the game's
// own mask messages (the disconnect box's stepping in, lost_controller.cpp;
// findings/26 s.60). Returns how many moved. Game main thread.
int MoveMasks(PPCContext& ctx, uint8_t* base, int from, int to);

// The player whose Crash carries player p's mask, -1 = none / not known
// (the "who rides whom" record, kept by player number; online mask_sync).
int MaskHostOf(int p);
// ONLINE: another PC's player p died just now and nobody else is on foot (masks
// don't count: they ride somebody): the level's own death rule must see it here
// too and restart at the checkpoint on every PC.
// `take` = the rule reads it now (net/mask_sync.h OwnerDied: once per death).
bool LastOnFootDied(int p, bool take = false);
// ONLINE: WHOSE VIEW DOES THIS PC SHOW? Its own player's while they are on
// foot; the one carrying them while they are a mask; and while they are out
// (dead, the countdown running) a partner's still in the game: the one watched
// last, else the nearest. One answer for everything that follows "the" player:
// the camera, the ears, the zone the world is drawn from, the game's focus
// player. -1 = nobody (not online / no player yet). Game main thread.
int OnlineViewPlayer();
// Is another player on foot here with room for player p's mask?
bool SomeoneCanCarry(int p);

// Moves ONE mask (player `rider`) from the Crash carrying it onto player `to`'s
// (on foot), the same detach + attach messages as MoveMasks. Online: a copy's
// mask rode another Crash than its owner's (mask_sync). True = attached there.
bool MoveMaskTo(PPCContext& ctx, uint8_t* base, int rider, int to);

// Is a level being played (game state 5, its pause and menus included)?
// Safe from any thread.
bool InPlay();

// Is the loading screen up (drawn within the last 250 ms)? Any thread. InPlay()
// turns true BEFORE loading ends (the debug console's `wait level` found
// that: its photo showed "Loading"), so "playable" = InPlay() && !Loading().
bool Loading();

// Player p's character (Crash), 0 if none (the game object's list / ours).
uint32_t CharacterOfPlayer(int p);

// While players 3-4's spawn event is built (as player 2): which player (2-3),
// else -1. The outfits (players/outfits.cpp) answer for that player.
int BuildingSpawnFor();

// The titan player p has jacked (rides), 0 if on foot / none.
uint32_t TitanOfPlayer(int p);

// The player whose Crash carries player p as a mask, -1 if none.
int HostPlayerOf(int p);

// The front end's "controller of player p" (sub_82266130) answers for player
// p + shift on THIS thread until set back to 0 (the loading screen's paws run
// the game's own two-player update a second time for players 3-4).
void ShiftControllerLookup(int shift);
}  // namespace more_players
// The loading screen's paws ask "controller of player p?" while the game
// updates / draws them; online the session answers (true + the answer), and the
// other PCs' players' sticks aren't read (more_players_loading.cpp).
namespace more_players_loading {
bool AnswersLookup(int player, int32_t* controller);
bool RemotePawStick(uint32_t controller);
}  // namespace more_players_loading
namespace more_players {

}  // namespace more_players

struct PPCContext;
namespace menu_input {
// The player whose menu is on screen (menu_input.cpp's rules: who paused, who
// interacted with the totem, ...), -1 = anyone (also outside play). For menu
// buttons we read ourselves (the save list's X / Y, the name screen's X).
int CurrentMenuOwner(PPCContext& ctx, uint8_t* base);
// Does player p (0-3) play right now? (Player 1 always does.)
bool PlayerPlays(int p);
// Is one of the game's menus on screen: the front end (title, main menus),
// or in a level the pause / totem / save menus, a question box, the level-up
// screen? Any thread (reads the front end's flags). The keyboard's keys
// follow it (input/bindings.h "PLAY AND MENUS").
bool MenuOnScreen();
// The game's own question box (Yes / No) is up. Any thread.
bool QuestionShowing();
// Did player p (0-3) press B at an object (a totem, the chest...) in the last
// 1.5 seconds? That B's RELEASE isn't "turn into a mask" (more_players.cpp's
// mask checks ask; game main thread).
bool InteractedRecently(int p);
// Who last pressed "use" at something (a villager, the totem...), -1 = nobody
// yet, and when (gameplay/talk_skip.cpp: whose conversation it is).
int LastInteractor();
std::chrono::steady_clock::time_point LastInteraction();
}  // namespace menu_input

namespace more_players_frontend {
// Sets up players 3-4's counter prompts (call once the in-game HUD is set up).
void SetUpInGame(PPCContext& ctx, uint8_t* base);
// One hit on player p's (0-3) combo meter, like a landed hit (debug FIFO).
void AddComboHit(PPCContext& ctx, uint8_t* base, int player);
// ONLINE COMBOS (2026-11-28): each player's combo is counted on THEIR OWN PC
// only. ComboOf = player p's meter here (hits in a row, 0 once the combo has
// broken; level = the multiplier step, meter +3136); false = no meter.
// SetComboFromOwner = another PC's player: their meter here follows the
// count their PC sent (the game's own add-hit / break, so it animates the
// same); hits landed by their copy HERE no longer count (the meter's two
// functions are wrapped). Game thread.
bool ComboOf(int player, int& hits, int& level);
void SetComboFromOwner(PPCContext& ctx, uint8_t* base, int player, int hits);
// Shows player p's (0-3) "counter now" prompt, as a titan's heavy attack does (debug FIFO).
void ShowCounterPrompt(PPCContext& ctx, uint8_t* base, int player);
}  // namespace more_players_frontend

namespace more_players_markers {
// Reads players 3-4's marker pictures (<user data>/markers/HUD_coop_player_
// three.png / four.png) and registers the data patch that adds them to the
// in-game menu packages. With --local_players 3 or 4; call before
// data_patcher::Install().
void Register();
}  // namespace more_players_markers
