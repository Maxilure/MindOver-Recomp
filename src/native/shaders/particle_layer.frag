// =============================================================================
// particle_layer.frag -- puts the low-resolution particle layer on the scene
// =============================================================================
// LOW-RES PARTICLES (particle_resolution, native_renderer.cpp "PARTICLE
// LAYER"): a run of see-through sprites was drawn into a smaller layer that
// started as (0, 0, 0, 1). Its colour holds the LIGHT they add (C) and its
// alpha how much of the scene still SHOWS through them (T: every normal
// "over" sprite multiplies it by 1 - its alpha; an additive one leaves it).
// For any mix of additive and "over" sprites, drawing them one by one onto
// the scene gives   scene x T + C.   This pass does exactly that, with the
// pipeline's blending (colour: ONE x layer + SRC_ALPHA x scene; the scene's
// own alpha kept), reading the layer with bilinear filtering (upscaled).
// The vertex side is depth_copy.vert: one triangle over the whole target.
// =============================================================================
#version 450

layout(set = 0, binding = 0) uniform sampler2D u_layer;

layout(push_constant) uniform Push {
  vec4 inv_target_size;  // xy = 1 / the scene surface's size in pixels
} push;

layout(location = 0) out vec4 out_colour;

void main() {
  out_colour = texture(u_layer, gl_FragCoord.xy * push.inv_target_size.xy);
}
