// =============================================================================
// native/seen_scenery.h -- rays against the scenery that is DRAWN
// =============================================================================
// WHY (2027-01-01, the free camera, findings/78): the game's own rays know its
// COLLISION meshes only. The designers left collision off everything the
// player can't reach and the original camera never goes behind: pipes, rocks,
// whole cliffs. A camera the player turns does go behind them, and the
// player was hidden in every second direction in some places. So the free
// camera asks here as well, about the meshes the renderer draws.
//
// HOW: while somebody has the free camera on, every opaque level mesh the
// recorder sees (recorder.cpp) is kept here: its triangles in world space,
// copied once. The first ray that comes near one sorts them into a tree of
// boxes, so a ray costs microseconds. Only level geometry: what never moves
// and is filled in (no see-through, no cut-out leaves, no props or characters).
//
// PROPS ARE SOMETHING ELSE (playtest, 2027-01-01: props shouldn't obscure the
// view or push the camera, not just breakable ones). A mesh of the level itself
// is stored where it stands (its matrix is the identity); a prop (crates,
// totems, fences, plants, signs, doors) is a shape of its own PUT somewhere by
// its matrix. Props never stop the camera; one that really hides the player
// gets a soft round HOLE about them in that view (shaders/see_through.glsl),
// opening and closing gradually; the rest of it stays solid. Floors (dig spots,
// mounds, patches of ground) and pickups never do; platforms that move, tilt
// or hang in the air are props. Only with the free camera.
//
// Port's renderer only (nothing is recorded otherwise: no hits, the game's
// rays still work). Game main thread only.
#pragma once

#include <cstdint>

#include "frame.h"

namespace seen_scenery {

// Somebody wants rays: meshes are noted from now on (lapses after a few
// seconds without a call, and everything is let go). `at` = where the player
// is: what was last seen long ago and far from there is dropped.
void Want(const float at[3]);
// Another level: nothing kept is there any more.
void Forget();
// A mesh the game draws (recorder.cpp): `world` = its matrix, column-major.
// Sets its see_through / hole when it is a prop in the way in the view being
// drawn (frame.h DrawCommand).
void Note(native::DrawCommand& draw, const float world[16]);
// The same for a prop that bends (the big snapping plants): drawn like a
// character, its `count` vertices (host order, `words` floats apart, position
// first) and triangles made anew every frame.
void NoteSkinned(native::DrawCommand& draw, const float* vertices, uint32_t words, uint32_t count,
                 const uint16_t* indices, uint32_t index_count, const float world[16]);
// This frame's free camera of `view` (player 0-3; the one picture: whoever it
// shows): from `eye` to the player at `point`. Once per frame and view.
void Look(int view, const float eye[3], const float forward[3], const float up[3], const float point[3], float size,
          bool active, float dt);  // size: 1 = Crash, more for a titan; active false = gliding back to the original
// `view` has no free camera (any more), or a cutscene has the picture: all solid.
void Stop(int view);
// GLOWS of a see-through prop (a save totem's light): is any prop see-through
// now, and the share of its light a glow at this CAMERA-space place keeps in the
// view being drawn (1 = not near one).
bool AnySeeThrough();
float GlowShare(const float at[3]);
// `view` is shown `host`'s picture (a mask in split screen): the same props are
// see-through. Until its own next Look.
void LookAs(int view, int host);
// Does a prop seen lately stand at this place?
bool OnProp(const float at[3]);
// How far from `from`, on the line to `to`, the first drawn surface of the
// LEVEL (not a prop's) is, in units;
// 1e30 = nothing in the way.
float Hit(const float from[3], const float to[3]);

}  // namespace seen_scenery
