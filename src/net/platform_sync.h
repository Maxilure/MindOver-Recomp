// =============================================================================
// net/platform_sync.h -- online: a balancing platform tilts the same way on
// every screen (2026-12-29; docs/findings/72-online-synchronization.md s.31)
// =============================================================================
//
// THE PROBLEM (report: "the co-op balancing platforms don't care about the
// other player standing on them"): every PC works out the tilt itself, from
// everybody's weight: its own player, and the copies of the others. Both
// weights count, and add up, on every PC. But a copy walks where its owner was
// a moment ago, and the big stone platform hardly springs back: every
// difference in time stays in the tilt. Measured with two players walking
// about on it: without delay the two PCs stay within 0.004 rad; with a round
// trip of 0.3 s they were up to 0.21 rad (12 degrees) apart, for seconds, now
// and then tilting to opposite sides.
//
// NOW the host's tilt is the platform's. The host sends the angles and turning
// speeds of the platforms that move, 20 times a second; a guest goes on working
// them out itself (its own player's steps are felt at once), and is eased
// toward the host's.
//
// CBounceBehaviour (vtable 0x8202C2D4, world/tilting_platforms.cpp): +0x118 /
// +0x120 angle about x / z (radians), +0x124 / +0x12C their speeds, +0x190 the
// kind (7 = a rolling log: its z angle goes round). Update = sub_8212ABB0
// (f1 = time, r3 = the behaviour, r4 = the actor).
// A platform's name between PCs: the actor's name hash and its place.
// =============================================================================
#pragma once

#include <cstddef>
#include <cstdint>
#include <string>

struct PPCContext;

namespace net::platform_sync {

// Host -> guests (unreliable, the newest counts): [1] area epoch u32, [5]
// number u32 (counts up), [9] count, then count x 36: name 2 x u32, place
// 3 x f32, angle x, angle z, speed x, speed z (f32). All little-endian.
constexpr uint8_t kMsgPlatforms = 57;
void OnReceive(const uint8_t* data, size_t size, bool is_host);
// Once a frame while online, game main thread: the host sends.
void Tick(PPCContext& ctx);
void Reset();
std::string DebugStatus();  // a line of the console's `online`

}  // namespace net::platform_sync
