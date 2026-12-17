// Synchronize scripted enemy spawns by objective and event index. Each peer
// runs the game's spawn action with its own streamed data (findings/72 s.16).
#pragma once

#include <cstddef>
#include <cstdint>

namespace net::wave_sync {

constexpr uint8_t kMsgSpawn = 37;
constexpr uint8_t kMsgMenuChoice = 38;
void OnReceive(const uint8_t* data, size_t size);
void ExpectArea(uint32_t epoch);
void Reset(uint32_t epoch);

}  // namespace net::wave_sync
