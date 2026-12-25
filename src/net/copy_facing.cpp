// Another PC's character turned as its owner faces it: see copy_facing.h.
#include "copy_facing.h"

#include <cmath>
#include <cstring>

#include "../guest_memory.h"
#include "state_sync.h"

namespace net {
namespace {

constexpr uint32_t kPlacementOf = 0x1C;     // CPhysicsBehaviour -> -> the placement record
constexpr uint32_t kPlacementFlags = 0x110;  // its flag byte
constexpr uint8_t kMirrored = 0x08;

uint32_t Read(uint8_t* base, uint32_t a) {
  const uint8_t* p = GuestPtr(base, a);
  return uint32_t(p[0]) << 24 | uint32_t(p[1]) << 16 | uint32_t(p[2]) << 8 | p[3];
}
float ReadF(uint8_t* base, uint32_t a) {
  const uint32_t u = Read(base, a);
  float f;
  std::memcpy(&f, &u, 4);
  return f;
}
void WriteF(uint8_t* base, uint32_t a, float f) {
  uint32_t u;
  std::memcpy(&u, &f, 4);
  uint8_t* p = GuestPtr(base, a);
  p[0] = uint8_t(u >> 24), p[1] = uint8_t(u >> 16), p[2] = uint8_t(u >> 8), p[3] = uint8_t(u);
}

bool Mirrored(uint8_t* base, uint32_t actor, uint32_t matrix) {
  const uint32_t physics = LookupCachedPhysics(base, actor);
  const uint32_t holder = physics ? Read(base, physics + kPlacementOf) : 0;
  const uint32_t placement = holder && guest_memory::Readable(holder, 4) ? Read(base, holder) : 0;
  // (The record's first word is the matrix it writes: the right record.)
  if (placement && guest_memory::Readable(placement, kPlacementFlags + 4) && Read(base, placement) == matrix) {
    return (*GuestPtr(base, placement + kPlacementFlags) & kMirrored) != 0;
  }
  // No physics seen yet (its first frame): as the matrix is now. Right x
  // forward points down instead of up in a mirrored one.
  return ReadF(base, matrix + 0) * ReadF(base, matrix + 40) - ReadF(base, matrix + 8) * ReadF(base, matrix + 32) < 0.0f;
}

}  // namespace

void WriteCopyFacing(uint8_t* base, uint32_t actor, uint32_t matrix, float yaw) {
  const float s = std::sin(yaw), c = std::cos(yaw);
  const float side = Mirrored(base, actor, matrix) ? -1.0f : 1.0f;
  WriteF(base, matrix + 0, side * c), WriteF(base, matrix + 4, 0.0f), WriteF(base, matrix + 8, side * -s);
  WriteF(base, matrix + 32, s), WriteF(base, matrix + 36, 0.0f), WriteF(base, matrix + 40, c);
}

}  // namespace net
