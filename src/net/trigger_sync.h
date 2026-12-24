// =============================================================================
// net/trigger_sync.h -- online: "somebody is in this spot" is said by that
// player's own PC (2026-12-24)
// =============================================================================
//
// THE PROBLEM (seen in a two-PC test): a guest's player walked into the spot
// that starts a cutscene. On their PC it started at once; on the host it
// starts when the host's COPY of that player gets there too. A copy follows
// within a few hundredths of a second, but a cutscene stops everybody where
// they are: the owner stands still one step inside the spot, the copy one step
// outside it. The host's cutscene came 5 seconds later, when the guest's was
// over and the copy moved on.
//
// NOW: a guest tells the host which trigger volumes its own player is in (the
// ones its scripts ask about), and the host's scripts count that player as
// being there. By the volume's NAME (two words, the same on every PC). Said
// again twice a second while it holds; the host forgets it after 2 s without a
// word, so a lost connection never leaves a ghost in a spot.
// Only scripts that ask for "any player", "the player the camera follows"
// (any player's, findings/26 s.69) or this very player are answered so.
// =============================================================================
#pragma once

#include <cstddef>
#include <cstdint>

struct PPCContext;

namespace net::trigger_sync {

// Guest -> host (reliable): [1] slot, [2] volume name u64, [10] 1 in / 0 out,
// [11] area epoch u32 (LE).
constexpr uint8_t kMsgInVolume = 49;
void OnReceive(const uint8_t* data, size_t size, int slot);

// After a trigger volume's check (world/trigger_volume_hooks.h; session_sync
// calls it first): `inside` = this PC's own player stands in it. Guests note
// and tell; the host may answer yes for a guest's player.
void AfterCheck(PPCContext& ctx, uint32_t requirement, bool inside);
void Tick();  // once a frame while online
void Reset();

}  // namespace net::trigger_sync
