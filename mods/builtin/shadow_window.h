#pragma once

#include <string>

// The environment shadow map as receivers see it, shared by Shadow Fixes and
// Depth Texture Shadows (they are incompatible, so it has one owner at a time).
// See shadow_window.cpp.
namespace builtin::shadow_window {

// This program hook writes only its own shader uniform. Returns the next
// link when entry identifies this hook.
__attribute__((weak)) void* use_program_next(void* entry);

// GLSL for receivers: `uniform highp float mbShadowMetres;` and
// `highp float mbShadowCover(highp vec2 uv)`, 1 inside the map and 0 outside.
// Goes before its first use. mbShadowMetres is metres of light depth per unit
// of the depth the receivers compare (0 until known); only set for an owner
// that activated.
extern const char kCoverGlsl[];

// vs_renderdepth_biased, the depth writer of trees (shader flag 0x8000: leaves
// and bark), rewritten in place: it loses its clip-z bias and draws the tree
// kTreeDrop lower. Returns whether anything changed.
bool rewrite_tree_writer(std::string* text);

// A view of rgl_config for plain_receivers, under the owner's id: from its activate
// (activate below does it for its owner). Returns whether it is in place.
bool track_config(const char* owner_id);

// Whether receivers keep the engine's own 2x2 depth-test blend, with no smoothing of
// their own: quick plant shadows with shadow map quality 1 or 2, the cheaper tiers.
// The shaders are read when the game starts, so a change applies after a restart.
bool plain_receivers();

// Import hooks (glUseProgram, glLinkProgram): from the owner's prepare, before
// the game library loads. Returns whether they are in place.
bool prepare();

// Function hooks under the owner's id: from its activate. depth_unit_ranges is
// how many map depth ranges one unit of the receivers' compared depth spans
// (2 for window depth, 1 for clip z). Returns whether mbShadowMetres is set.
bool activate(const char* owner_id, float depth_unit_ranges);

}  // namespace builtin::shadow_window
