#pragma once

#include <GLES2/gl2.h>

namespace builtin::shadow_restore {

bool register_with_framework();

// Pixels for an empty render target the engine creates without any: transparent
// for an RGBA8 or alpha target up to 256x256 (character silhouettes), else NULL.
const void* empty_target_pixels(GLsizei width, GLsizei height, GLenum format, GLenum type);

}  // namespace builtin::shadow_restore
