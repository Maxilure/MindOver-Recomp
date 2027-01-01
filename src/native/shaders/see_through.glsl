// =============================================================================
// see_through.glsl -- a solid thing drawn see-through, by leaving pixels out
// =============================================================================
// A soft round hole about the player. For props standing between the free camera and its player (seen_scenery.h).
// Leaving pixels out in a fixed 4 x 4 pattern instead of blending: the thing
// stays in its place in the drawing order and in the depth buffer, and
// whatever is drawn later still lands behind it.

// The share of the pixels to draw here. `packed`, `hole`: frame.h DrawCommand
// see_through / hole. `clip`: this pixel's clip-space position. Only where the
// thing is nearer than the player: what stands behind them stays whole.
float ShareInHole(uint packed, uint hole, vec4 clip) {
  float share = float(packed & 1023u) / 1023.0;
  float radius = float((packed >> 10) & 4095u) / 4095.0 * 8.0;
  vec2 middle = (vec2(float(hole & 2047u), float((hole >> 11) & 2047u)) / 2047.0 - 0.5) * 4.0;
  float player = float(hole >> 22) / 1023.0 * 51.2;
  if (clip.w > player - 0.3) return 1.0;
  float off = length((clip.xy / max(clip.w, 1e-4) - middle) * vec2(16.0 / 9.0, 1.0));
  return mix(share, 1.0, smoothstep(0.45, 1.0, off / max(radius, 1e-4)));
}
bool LeftOut(float share) {  // share of the pixels that stay, 0..1
  const float order[16] = float[16](0.0, 8.0, 2.0, 10.0, 12.0, 4.0, 14.0, 6.0,
                                    3.0, 11.0, 1.0, 9.0, 15.0, 7.0, 13.0, 5.0);
  ivec2 at = ivec2(gl_FragCoord.xy) & 3;
  return share <= (order[at.y * 4 + at.x] + 0.5) / 16.0;
}
