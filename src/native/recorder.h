// =============================================================================
// native/recorder.h -- writes down what the game draws, for the native renderer
// =============================================================================
//
// "Shadow mode" (docs/findings/08, section 6): the game keeps calling its own
// Xbox renderer backend (the xn* classes -> D3D -> emulated GPU), untouched.
// The recorder installs handlers (pddi/intercept.h) on a few of those calls;
// each handler lets the original run, then reads what it did from the game's
// objects and appends it to a native::Frame (frame.h):
//
//   xnContext::BeginPrims        immediate-mode geometry starts: remember the
//                                material, matrix, textures, render states
//   xnContext::BeginIndexedPrims the same with an index list (characters,
//                                skinned by the game's CPU every frame)
//   xnContext::EndPrims          the game has written the vertices (and
//                                indices): copy them
//   xnContext::DrawPrimBuffer    a static mesh is drawn with a material...
//   xnPrimBuffer::Draw           ...one call per material pass: record it
//   D3D SetRenderTarget /        the surfaces (render targets) drawn into;
//     SetDepthStencilSurface     hooked at D3D level because the game's
//   D3D Clear / Resolve          post-processing calls these directly
//   D3D BeginTiling              surfaces rendered in strips: their full size
//   xnContext::EndFrame          its resolve is the finished picture
//   xnContext::v95 / v96 / v97   two-sided stencil (only D3D keeps these)
//
// Calls the native renderer can't draw yet are counted and reported once
// each in the log ("not drawn natively yet: ..."), so the gaps are visible.
// Findings: docs/findings/09 (2D screens), docs/findings/10 (3D world),
// docs/findings/11 (characters).
//
// THREADS: the game draws from its main thread only (every call in the
// traces of findings/08), and the frame-end listener that calls TakeFrame
// runs there too, so the recorder needs no locks.
// =============================================================================

#pragma once

#include "frame.h"

namespace native::recorder {

// Installs / removes the handlers. Install once (the renderer does it).
void Install();
void Uninstall();

// Main thread, right after xnDisplay::SwapBuffers: hands over the frame the
// game just finished (swapped into `out`, whose old buffers get reused) and
// starts the next one, recorded only if `record_next` (recording costs a
// little CPU per draw, so it's off while the emulated picture is shown).
void TakeFrame(Frame& out, bool record_next);

// The xnContext of the mesh draw in progress (inside xnContext::DrawPrimBuffer,
// so also during the material's set-up), 0 outside one or when the recorder
// isn't installed. Main thread.
uint32_t CurrentMeshContext();

// Is this frame being recorded for the port's renderer? Main thread.
bool Recording();

// SPLIT SCREEN (frame.h ViewCommand): the view `view` of the world just ended
// (compose = false: save its picture), or the last of `count` views did
// (compose = true: put them all on the bound colour surface). Main thread.
// stacked: 2 views top / bottom; three / three_top: 3 views' lone view (split_screen::Layout)
void MarkView(bool compose, int view, int count, bool stacked = false, uint8_t three = 0, bool three_top = false,
              bool swapped = false);

// The next colour copy (up to the next draw) is the water's mirror image: how
// it is made this frame (frame.h, ResolveCommand::Mirror; world/far_objects.cpp).
void MarkMirrorCopy(bool reuse);

// THE PORT'S OWN DRAWS IN THE GAME'S PICTURE (2026-12-19, first user: the
// in-game Wii cursor, ui/wii_cursor.cpp). `fn` is called once per recorded
// frame, inside xnContext::EndFrame right before the finished picture is
// resolved into the frontbuffer (everything the game drew, HUD and menus
// included, is in the bound colour surface by then), with that surface's
// size in the game's pixels (its full picture: wider than 1280 for a wide
// picture). Inside it, AddOwnDraw appends a draw to the frame like one of the
// game's: it goes through the same renderer, photos, A/B... (the emulated
// picture never sees it). Main thread.
using BeforeFrontbufferFn = void (*)(uint8_t* base, uint32_t surface_width, uint32_t surface_height);
// Two places: the subtitles (subtitles/subtitles.cpp) and, `on_top` of them,
// the Wii cursor. A second call for the same place replaces the first.
void AddBeforeFrontbuffer(BeforeFrontbufferFn fn, bool on_top);
// Appends `d` (immediate geometry: `vertex_count` vertices of `d.layout`,
// host-order 32-bit words) drawn into the bound colour surface over all of
// it (viewport, targets filled here). Only inside the callback above.
void AddOwnDraw(DrawCommand d, const uint32_t* words, uint32_t vertex_count);

// A line of text has written its last glyph (ui/mirror.cpp): the letters held
// back until all its outlines are drawn go in now (recorder.cpp HoldLetters).
void ReleaseLetters();

}  // namespace native::recorder
