// =============================================================================
// world/trigger_volume_hooks.cpp -- the only override of sub_822A6188
// (CRequirementTriggerVolume's check); features listen here (why: the header);
// and the game's list of trigger volumes, which may no longer be full (below)
// =============================================================================
#include "world/trigger_volume_hooks.h"

#include <cstring>
#include <vector>

#include <rex/logging.h>
#include <rex/ppc/context.h>
#include <rex/ppc/func.h>
#include <rex/system/kernel_state.h>
#include <rex/system/xmemory.h>

#include "guest_memory.h"

extern "C" REX_FUNC(__imp__sub_822A6188);  // CRequirementTriggerVolume: "ready?"

namespace trigger_volume_hooks {
namespace {

// Function-local statics: registration may run during static initialisation
// of other files, in any order.
std::vector<Listener>& Answers() {
  static std::vector<Listener> list;
  return list;
}
std::vector<Listener>& Watches() {
  static std::vector<Listener> list;
  return list;
}

}  // namespace

void AfterCheckAnswer(Listener listener) { Answers().push_back(listener); }
void AfterCheckWatch(Listener listener) { Watches().push_back(listener); }

}  // namespace trigger_volume_hooks

extern "C" REX_FUNC(sub_822A6188) {
  using namespace trigger_volume_hooks;
  const uint32_t requirement = ctx.r3.u32;
  __imp__sub_822A6188(ctx, base);
  for (Listener listener : Answers()) listener(ctx, base, requirement);
  for (Listener listener : Watches()) listener(ctx, base, requirement);
}

// =============================================================================
// A FULL LIST OF TRIGGER VOLUMES (2026-12-25, docs/findings/72 s.29)
// =============================================================================
// Every trigger volume of the loaded area stands in ONE list ({begin
// 0x825A549C, end +4, room +8}), and a level script finds "its" volume there by
// name, ONCE: when an area has finished loading (sub_822EFB80 -> ... -> the
// requirement's own set-up sub_822A6468 -> the search sub_821758D0). The list
// has room for 84 (its constructor sub_824A7098: 336 bytes), which is what one
// screen ever needs: one player, one area and its neighbours. sub_82175A98
// (r3 volume, r4 on / off; the check at 0x82175B1C) leaves a volume out without
// a word when there is no room.
//
// Split screen and online play keep the areas around EVERY player loaded. Two
// players two areas apart on Wumpa Island: 84 of 84, and the volume in front of
// N. Gin's lab was one of those left out. Its script then waits for a volume it
// never found: the story stops there, on every PC, until the game is
// restarted. Any story trigger can be the one that doesn't fit.
//
// So: before a volume is switched on with the list full, the list moves to a
// bigger array of ours (the game only ever goes through the three pointers).
// The old array stays as it is: somebody may be walking through it right now.
// =============================================================================
extern "C" REX_FUNC(__imp__sub_82175A98);
extern "C" REX_FUNC(sub_82175A98) {
  constexpr uint32_t kList = 0x825A549C, kEnd = kList + 4, kRoom = kList + 8;
  const auto read = [&](uint32_t a) {
    const uint8_t* p = GuestPtr(base, a);
    return uint32_t(p[0]) << 24 | uint32_t(p[1]) << 16 | uint32_t(p[2]) << 8 | p[3];
  };
  const auto write = [&](uint32_t a, uint32_t v) {
    uint8_t* p = GuestPtr(base, a);
    p[0] = uint8_t(v >> 24), p[1] = uint8_t(v >> 16), p[2] = uint8_t(v >> 8), p[3] = uint8_t(v);
  };
  const uint32_t begin = read(kList), end = read(kEnd), room = read(kRoom);
  if ((ctx.r4.u32 & 0xFF) != 0 && begin && end >= room && end > begin && end - begin < 0x10000) {
    const uint32_t used = end - begin, bytes = used * 4;
    const uint32_t bigger = rex::system::kernel_memory()->SystemHeapAlloc(bytes);
    if (bigger) {
      std::memset(GuestPtr(base, bigger), 0, bytes);
      std::memcpy(GuestPtr(base, bigger), GuestPtr(base, begin), used);
      write(kList, bigger), write(kEnd, bigger + used), write(kRoom, bigger + bytes);
      REXLOG_INFO("Trigger volumes: the game's list was full ({}): it has room for {} now", used / 4, bytes / 4);
    } else {
      REXLOG_ERROR("Trigger volumes: the game's list is full ({}) and there is no memory for a bigger one", used / 4);
    }
  }
  __imp__sub_82175A98(ctx, base);
}
