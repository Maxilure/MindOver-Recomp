// =============================================================================
// movie_sides.glsl -- what fills the sides of a 16:9 picture in a wider one
// =============================================================================
// The port's `movie_sides` setting (Options, Display, "Movie Sides"): a
// prerecorded movie (bink.frag) and, since 2026-12-09, a 3D CUTSCENE
// (present.frag: the in-engine cutscene is narrowed to the original 16:9
// framing) keep the 16:9 picture in the middle; the sides show one of:
//
//   BLURRED (1): the 16:9 picture zoomed over the whole wide picture (cropped
//     top and bottom, nothing stretched), BLURRED (a spiral of taps over a
//     wide radius), DARKENED, and darker still right next to the 16:9 edges
//     (a soft shadow that frames the sharp picture on top).
//   AURORA (2): each side glows with the colours of the picture's NEAREST
//     EDGE at the same height. The farther out, the wider the strip of the
//     picture it averages (up and down, and a little inward), the more
//     saturated and the dimmer: the edge's colours spill out like a soft
//     light and fade to black before the screen's edge. Faint vertical
//     curtains ride on it, their phase taken from the colours themselves,
//     so they shift as the picture changes (no clock needed).
//
// The includer defines, BEFORE including this file:
//   vec3 SidesSample(vec2 uv)  -- the 16:9 picture's colour at uv 0..1
// Coordinates used below:
//   clip_x -- -1..1 across the WHOLE wide picture;
//   wide   -- the wide picture's aspect / 16:9 (> 1);
//   the 16:9 picture covers |clip_x| <= 1 / wide, the whole height.
// =============================================================================

// Blurred look (tuning knobs).
const int kSidesBlurTaps = 48;           // spiral taps (golden angle)
const float kSidesBlurRadius = 0.07;     // blur radius in picture widths
const float kSidesBlurBrightness = 0.45; // the backdrop's brightness
const float kSidesShadowWidth = 0.12;    // clip units beside the picture's edge
const float kSidesShadowDark = 0.35;     // brightness right at the edge (x brightness)

// Aurora look (tuning knobs).
const int kAuroraTaps = 32;           // samples along the picture's edge
const float kAuroraSpreadNear = 0.02; // spread (picture widths) right at the edge
const float kAuroraSpreadFar = 0.9;   // extra spread per picture width away
const float kAuroraInset = 0.10;      // how far into the picture it looks (picture widths)
const float kAuroraFade = 3.0;        // brightness = exp(-fade x distance in picture widths)
const float kAuroraStart = 0.80;      // brightness right at the picture's edge
const float kAuroraSaturation = 1.35; // colour boost (1 = the picture's own)
const float kAuroraCurtains = 0.22;   // strength of the vertical curtains

// BLURRED: `zoomed_uv` = the 16:9 picture's uv of this pixel once the picture
// is zoomed over the whole wide one (x 0..1 across the wide picture, y
// cropped: 0.5 + (v - 0.5) / wide).
vec3 SidesBlurred(vec2 zoomed_uv, float clip_x, float wide) {
  vec3 sum = vec3(0.0);
  for (int i = 0; i < kSidesBlurTaps; ++i) {
    // Taps on a golden-angle spiral, sqrt spacing = even coverage; the
    // radius is kept round on screen (v scaled by the picture's 16:9).
    float r = kSidesBlurRadius * sqrt((float(i) + 0.5) / float(kSidesBlurTaps));
    float a = float(i) * 2.39996323;
    vec2 uv = zoomed_uv + vec2(cos(a), sin(a) * (16.0 / 9.0)) * r;
    sum += SidesSample(clamp(uv, vec2(0.0), vec2(1.0)));
  }
  vec3 colour = sum / float(kSidesBlurTaps) * kSidesBlurBrightness;
  // Framing: darker toward the picture's edge (|x| = 1 / wide in clip units).
  float edge = abs(clip_x) - 1.0 / wide;
  return colour * mix(kSidesShadowDark, 1.0, smoothstep(0.0, kSidesShadowWidth, edge));
}

// AURORA: `v` = this pixel's height, 0..1 (the picture's v: it fills the
// whole height).
vec3 SidesAurora(float clip_x, float v, float wide) {
  float half_width = 1.0 / wide;                           // the picture's half width, clip units
  float outside = max(abs(clip_x) - half_width, 0.0);      // clip units beside the picture
  float d = outside / (2.0 * half_width);                  // in picture widths
  bool right = clip_x > 0.0;
  float spread = kAuroraSpreadNear + kAuroraSpreadFar * d;  // picture widths
  vec3 sum = vec3(0.0);
  float weights = 0.0;
  for (int i = 0; i < kAuroraTaps; ++i) {
    float f = (float(i) + 0.5) / float(kAuroraTaps) * 2.0 - 1.0;  // -1..1 along the edge
    float inset = kAuroraInset * fract(float(i) * 0.6180339) * (0.3 + min(d * 2.0, 1.0));
    float u = right ? 1.0 - inset : inset;
    float tap_v = v + f * spread * (16.0 / 9.0);
    float w = exp(-2.5 * f * f);
    sum += SidesSample(clamp(vec2(u, tap_v), vec2(0.0), vec2(1.0))) * w;
    weights += w;
  }
  vec3 colour = max(sum / weights, vec3(0.0));
  float lum = dot(colour, vec3(0.299, 0.587, 0.114));
  colour = max(mix(vec3(lum), colour, kAuroraSaturation), vec3(0.0));
  // Curtains: soft vertical waves, sloping a little as they move outward.
  float phase = v * 23.0 - d * 7.0 + lum * 6.2831853 + (right ? 1.7 : 0.0);
  float curtains = 1.0 - kAuroraCurtains * smoothstep(0.0, 0.08, d) *
                             (0.5 + 0.5 * sin(phase) * sin(phase * 0.43 + 1.1));
  return colour * kAuroraStart * exp(-kAuroraFade * d) * curtains;
}
