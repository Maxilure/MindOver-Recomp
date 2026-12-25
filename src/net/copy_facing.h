// =============================================================================
// net/copy_facing.h -- turning another PC's character (or the host's enemy) the
// way its owner faces it, without turning it inside out
// =============================================================================
//
// A character's world matrix (actor +0x2C) has four rows: right, up, forward,
// position. Our online code writes the first and third from the owner's facing.
//
// THE GAME MIRRORS BODIES ON PURPOSE. Many animations exist for one side only;
// for the other side the game plays the same one on a body that is flipped left
// to right. A fight state says so with message 0x11 ("mirror": kind 0 = toggle,
// else the value in +0x14), and two parts of the character listen:
//   * its physics (sub_8217E330): bit 0x08 of the flag byte at +0x110 of the
//     placement record *(*(CPhysicsBehaviour +0x1C)); its matrix writer
//     sub_8217BC40 then writes the right-hand row NEGATED;
//   * its drawing (sub_8218AEC8): bit 0x80 of the drawable's +0x194 = "the
//     other side of every triangle is the outside", as a flipped body needs.
// Our writes knew nothing of the first: a plain, unflipped matrix together with
// "draw the other side" = you look INTO the model. Enemies start mirrored about
// every second time, so on a guest's screen many of them (and now and then a
// partner) stood there inside out until an action of theirs flipped them back.
// (Found 2026-12-25 by reading every character's matrix on two PCs: the
// host's mirrored bodies had determinant -1, their copies +1. findings/72 s.29.)
// =============================================================================
#pragma once

#include <cstdint>

namespace net {

// Writes the right and forward rows of `matrix` (`actor`'s world matrix) for a
// character standing upright and facing `yaw` (0 = +z, a quarter turn = +x),
// mirrored if the game has the body mirrored now. Game main thread.
void WriteCopyFacing(uint8_t* base, uint32_t actor, uint32_t matrix, float yaw);

}  // namespace net
