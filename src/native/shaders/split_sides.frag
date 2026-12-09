// =============================================================================
// split_sides.frag -- split screen, three players, "Blurred Sides"
// =============================================================================
// With three players and split_screen_three_view = 1 (players/split_screen.h
// Layout), the third player's view is a quarter in the middle of its row.
// Beside it, this pass fills the row with that same view ZOOMED to the row's
// width (cropped top and bottom, nothing stretched), BLURRED (a golden-angle
// spiral of taps, like the cutscene sides of movie_sides.glsl) and DARKENED,
// darker still right next to the view (a soft shadow framing it).
//
// Drawn by RenderTargets::ComposeViews right after the views are put
// together, INTO THE FRAME, before the game draws its HUD and menus: so the
// pause menu, Options and HUD pieces that reach the sides are drawn on top of
// it. (2026-12-09: the first version drew it in the present pass, after
// everything, and covered the menus.)
//
// u_view = the third view's whole picture (its saved copy, 1x). Viewport =
// the whole frame, scissor = one side at a time; depth_copy.vert's full-screen
// triangle.
// =============================================================================
#version 450

layout(set = 0, binding = 0) uniform sampler2D u_view;

layout(push_constant) uniform SidesPush {
  float frame_width;   // the frame, pixels
  float row_top;       // the view's row, pixels (y down)
  float row_height;
  float view_left;     // the view inside the row, pixels
  float view_right;
} push;

layout(location = 0) out vec4 o_color;

const int kTaps = 48;            // spiral taps (golden angle)
const float kRadius = 0.07;      // blur radius, in view widths
const float kBrightness = 0.7;   // the backdrop's brightness
const float kEdgeDark = 0.5;     // brightness right at the view's edge (x kBrightness)
const float kEdgeWidth = 0.12;   // shadow width, in view widths

void main() {
  const vec2 p = gl_FragCoord.xy;
  // The view zoomed over its row: x 0..1 across the row, y cropped by the
  // same zoom (row width / view width).
  const float zoom = push.frame_width / (push.view_right - push.view_left);
  const float row_y = (p.y - push.row_top) / push.row_height;
  const vec2 zoomed = vec2(p.x / push.frame_width, 0.5 + (row_y - 0.5) / zoom);
  vec3 sum = vec3(0.0);
  for (int i = 0; i < kTaps; ++i) {
    float r = kRadius * sqrt((float(i) + 0.5) / float(kTaps));
    float a = float(i) * 2.39996323;
    vec2 uv = clamp(zoomed + vec2(cos(a), sin(a) * (16.0 / 9.0)) * r, vec2(0.0), vec2(1.0));
    sum += texture(u_view, uv).rgb;
  }
  vec3 colour = sum / float(kTaps) * kBrightness;
  const float edge = max(push.view_left - p.x, p.x - push.view_right) / (push.view_right - push.view_left);
  colour *= mix(kEdgeDark, 1.0, smoothstep(0.0, kEdgeWidth, edge));
  o_color = vec4(colour, 1.0);
}
