// =============================================================================
// cheats/spawn.h -- the cheat menu's Spawn section: titans (and, untested,
// enemies) next to a player
// =============================================================================
//
// WHAT: pick a titan from the list (or type a template name), pick how many,
// and it appears beyond the chosen player (seen from the camera). Titans can
// come KNOCKED OUT (down from the start, ready to jack with B). What the level
// hasn't loaded is loaded first (its package group, well under a second);
// villagers are refused (they crash this way); other templates by name are an
// experiment.
//
// HOW (findings/27 s.10):
//   * Everything in a level is made from a TEMPLATE named "<Group>:<Name>"
//     ("Characters:Ratcicle", "Collectables:c_mojoXL", "Villagers:RatcicleKid").
//     The game's creation function sub_82168620(template, actor name, 0,
//     position, 0, heap 8) takes a free one from the level's pool of ready-made
//     actors (sub_820B3998) or asks the scripts' GenerateObject to build one.
//     It is what brings a jacked titan along into the next level (the spawn
//     sub_8229C6F8 at 0x8229CA40). The actor is NAMED by the hash of the
//     template name (sub_82357020), like all of the game's: the name picks the
//     inventory section with its assets (see Spawn in spawn.cpp).
//   * KNOCKED OUT = THE LEVELS' "READY TO JACK" SPAWN: the titan's fight tree
//     starts in StartJackable (the bosses' trees: Stunned), as the level
//     scripts' DO_SpawnEnemy does for a titan they bring back (the start-state
//     global 0x825A4FB8, set by sub_8213E6D0 around the creation). An earlier
//     version held the stun meter at 0.5 ("one hit away from down"); it stays
//     as a fallback (StunPending in spawn.cpp, with the tries).
//   * The new actor needs its template's inventory section LOADED (spawning
//     without it crashed the game). Every template has one (a package group
//     of the same name); a section that isn't loaded in this level is loaded
//     first by taking a reference on it, then the spawn happens (Spawn,
//     CheckLoading in spawn.cpp). A name with no section is refused.
// =============================================================================
#pragma once

#include <array>
#include <cstdint>
#include <string>
#include <string_view>
#include <vector>

struct PPCContext;

namespace spawn {

// One thing the menu offers.
struct Entry {
  std::string label;          // what the menu shows ("Ratcicle")
  std::string template_name;  // what the game calls it ("Characters:Ratcicle")
  bool titan = false;         // can be knocked out (ready to jack)
};
struct Category {
  std::string label;  // "Titans", "Enemies", ...
  std::vector<Entry> entries;
};
// The menu's list (fixed; names from the game's data, findings/27 s.10).
const std::vector<Category>& Catalogue();

// Queue a spawn (any thread): `count` of `template_name` in front of player
// `player` (0-3), titans down and ready to jack when `knocked_out` (their
// fight tree starts in StartJackable / Stunned). Done at the next frame.
// at: an exact spot (3 floats) instead of in front of the player, or null.
// as_cheat false: not a cheat (the test course's own objects): achievements stay.
void Request(const std::string& template_name, int player, int count, bool knocked_out,
             const float* at = nullptr, bool as_cheat = true);

// The last spawn's outcome for the menu ("2 Ratcicle spawned", "... not in
// this level"), empty before any.
std::string LastResult();
// A platform message ("NEXT_WAIT_POINT", "PAUSE", "CONTINUE"...: a level
// script's DO_PlatformMessage) to that actor, sent at the next Tick. Any thread.
void SendPlatformMessage(uint32_t actor, const std::string& name);
// A PATH for that actor (a spawned platform), what a level script's
// CreatePath + AddPathPoint... do; made at the next Tick (its path follower
// is told to look again: it looks only once by itself, findings/69 s.9).
// type / speed_kind / speed / wait as the scripts' SetPathType / SetPathSpeed /
// SetPathPointWaitType; duration = SetPathPointDuration (s). Any thread.
void MakePath(uint32_t actor, const std::vector<std::array<float, 3>>& points, int type, int speed_kind, float speed,
              int wait, float duration);
// Every CPathFollowingBehaviour update (ground_physics.cpp's sub_82158830
// wrapper; game's main thread): which follower belongs to which actor.
void NotePathFollower(uint32_t follower, uint32_t actor);
// A spawn at an exact spot whose actor gets a path (MakePath) the moment it
// exists (not a cheat: the test course's moving platform). Any thread.
void RequestWithPath(const std::string& template_name, const float at[3], const std::vector<std::array<float, 3>>& path,
                     int type, float speed, int wait, float duration);
// The last actor a spawn made (0 = none yet). Any thread.
uint32_t LastSpawned();

// A titan's jacking behaviour (CJackingBehaviour, vtable 0x8202EF0C: among
// the actor's members or its AI controller's); 0 = none. The level-up card
// reads its HUD portrait's name key at +0x460 (ui/level_up_screen.cpp).
uint32_t JackingBehaviourOf(uint32_t actor);

// Game thread, once per frame (cheats.cpp's tick).
void Tick(PPCContext& ctx, uint8_t* base, bool in_level);

// Debug FIFO: "spawn <template> [player 1-4] [count] [ko]". False if malformed.
bool DebugCommand(std::string_view arguments);

}  // namespace spawn
