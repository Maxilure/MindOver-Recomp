// =============================================================================
// players/more_players_tutorials.cpp -- the pause menu's Tutorials page for
// players 3-4: their own titan's moves (findings/26 s.72)
// =============================================================================
//
// WHAT IT FIXES: with 3-4 players, a player 3 or 4 riding a titan who opened
// Pause -> Tutorials saw Crash's tutorials, not their titan's, and their jack
// wrote over player 2's entry.
//
// HOW THE ORIGINAL WORKS (read 2026-12-15):
// * After a successful jack, sub_8214D660 asks the game object which player
//   the rider is (sub_8226FD20) and calls sub_8214ED08(r3, r4 = that player):
//   it compares the titan's name with a list and stores the matching tutorial
//   group (20, 21, ... 25 = Ratcicle) in the FRONT END (*(0x8259B190)+0x34)
//   at +0x2164 when r4 == 0, else at +0x2168. A 2-player game has no third
//   case: player 3 or 4 landed in player 2's word.
// * The Tutorials page is CTutorialScreenAction (vtable 0x820259AC); its
//   Enter, slot 4 sub_820E4200, picks the group shown first (screen +0x20),
//   for the pause menu's owner (front end +0x2158):
//     front end +0x2190 bit 8 set -> the group at +0x2160 (opened from a hint);
//     owner 0 riding (game object +0x18) -> +0x2164, the titan icon shown
//       (screen +0x40 element +0x6E bit 0x80 clear);
//     owner 1 riding (+0x1C) -> +0x2168;
//     else player 1 or 2 a mask (co-op state 0x8259B11C/120 == 1) -> 14
//       (the mask's tutorials), else 0 (Crash's), the titan icon hidden.
//   Then sub_820E50A8(screen, group) fills the page's texts for that group.
// Measured before the fix (fake pads, Wumpa Island): player 1 on a Ratcicle
// (+0x2164 = 25), player 2 on foot (+0x2168 = 0); player 3 jacks a Ratcicle
// -> +0x2168 = 25 (player 2's word), player 3 has none.
//
// THE FIX:
// * sub_8214ED08 is wrapped: for players 3-4 the original runs as if for
//   player 2 (r4 = 1), the group it wrote is kept here per player, and player
//   2's word is put back.
// * sub_820E4200 is wrapped: the original runs; then, unless a hint chose the
//   group, the same rule is applied for all four players (the owner's titan
//   -> their group; else any player a mask -> 14; else 0) and, when that
//   differs from what the original picked, the group, the titan icon flag and
//   the page's texts (sub_820E50A8 again: it only sets texts) are redone.
//   One and two players: the rule gives the original's answer, nothing redone.
// =============================================================================

#include <cstdint>

#include <rex/logging.h>
#include <rex/ppc/context.h>
#include <rex/ppc/func.h>

#include "../guest_memory.h"
#include "more_players.h"

extern "C" REX_FUNC(__imp__sub_8214ED08);  // jack: the titan's tutorial group -> front end (r4 = player)
extern "C" REX_FUNC(__imp__sub_820E4200);  // CTutorialScreenAction slot 4: Enter (r3 = the screen)
extern "C" REX_FUNC(__imp__sub_820E50A8);  // the Tutorials page: show group r4 (texts only)

namespace {

constexpr uint32_t kUberGlobal = 0x8259B190;
constexpr uint32_t kFrontEnd = 0x34;          // uber +0x34
constexpr uint32_t kOwner = 0x2158;           // front end: who opened the pause menu (0-3)
constexpr uint32_t kGroupP1 = 0x2164, kGroupP2 = 0x2168;  // front end: each rider's titan group
constexpr uint32_t kFlags = 0x2190;           // front end byte: bit 8 = a hint chose the group
constexpr uint32_t kCoOpState = 0x8259B11C;   // u32 per player (4 in place, more_players.cpp); 1 = mask
constexpr uint32_t kStateMask = 1;
constexpr uint32_t kScreenGroup = 0x20;       // CTutorialScreenAction: the group shown
constexpr uint32_t kScreenTitanIcon = 0x40;   // its element; +0x6E bit 0x80 = hidden
constexpr uint32_t kMaskGroup = 14;

uint32_t g_group[4] = {};  // players 3-4's titan groups (0-1: the front end's own words)

uint32_t Read32(const uint8_t* base, uint32_t a) {
  const uint8_t* p = GuestPtr(base, a);
  return uint32_t(p[0]) << 24 | uint32_t(p[1]) << 16 | uint32_t(p[2]) << 8 | p[3];
}
void Write32(uint8_t* base, uint32_t a, uint32_t v) {
  uint8_t* p = GuestPtr(base, a);
  p[0] = uint8_t(v >> 24), p[1] = uint8_t(v >> 16), p[2] = uint8_t(v >> 8), p[3] = uint8_t(v);
}
uint32_t FrontEnd(const uint8_t* base) {
  const uint32_t uber = Read32(base, kUberGlobal);
  return uber ? Read32(base, uber + kFrontEnd) : 0;
}

}  // namespace

// The jack's tutorial bookkeeping: players 3-4 get their own word.
extern "C" REX_FUNC(sub_8214ED08) {
  const int p = int32_t(ctx.r4.u32);
  const uint32_t fe = FrontEnd(base);
  if (p < 2 || p > 3 || !fe) {
    __imp__sub_8214ED08(ctx, base);
    return;
  }
  const uint32_t players_2 = Read32(base, fe + kGroupP2);
  ctx.r4.u32 = 1;  // the original's "not player 1" word, borrowed for the call
  __imp__sub_8214ED08(ctx, base);
  g_group[p] = Read32(base, fe + kGroupP2);
  Write32(base, fe + kGroupP2, players_2);
  REXLOG_INFO("Co-op: player {} jacked a titan: its tutorial group is {} (player 2's {} kept)", p + 1,
              g_group[p], players_2);
}

// The Tutorials page opens: the original's choice, then the four-player rule.
extern "C" REX_FUNC(sub_820E4200) {
  const uint32_t screen = ctx.r3.u32;
  const PPCContext entry = ctx;
  __imp__sub_820E4200(ctx, base);
  const uint32_t fe = FrontEnd(base);
  if (!fe || !screen || (*GuestPtr(base, fe + kFlags) & 0x08)) return;  // a hint chose the group
  const int owner = int32_t(Read32(base, fe + kOwner));
  bool any_mask = false;
  for (int p = 0; p < 4; ++p) any_mask |= Read32(base, kCoOpState + 4 * uint32_t(p)) == kStateMask;
  uint32_t group = 0;
  bool titan_icon = false;
  if (owner >= 0 && owner <= 3 && more_players::TitanOfPlayer(owner)) {
    group = owner == 0 ? Read32(base, fe + kGroupP1) : owner == 1 ? Read32(base, fe + kGroupP2) : g_group[owner];
    titan_icon = true;
  } else if (any_mask) {
    group = kMaskGroup;
  }
  if (group == Read32(base, screen + kScreenGroup)) return;  // the original's answer (1-2 players)
  Write32(base, screen + kScreenGroup, group);
  if (const uint32_t icon = Read32(base, screen + kScreenTitanIcon)) {
    uint8_t& bits = *GuestPtr(base, icon + 0x6E);
    bits = titan_icon ? uint8_t(bits & 0x7F) : uint8_t(bits | 0x80);
  }
  PPCContext c = entry;
  c.r1.u32 = entry.r1.u32 - 256;  // below the caller's frame
  c.r3.u32 = screen;
  c.r4.u32 = group;
  __imp__sub_820E50A8(c, base);
  REXLOG_INFO("Co-op: Tutorials page for player {}: group {} ({})", owner + 1, group,
              titan_icon ? "their titan" : any_mask ? "a mask is in play" : "Crash");
}
