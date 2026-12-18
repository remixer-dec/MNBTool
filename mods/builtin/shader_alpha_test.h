#pragma once

// Shader Compatibility rule 7: alpha test variants the shader set lacks.
namespace builtin::shader_compatibility::alpha_test {

bool prepare();
bool activate(const char* owner_id);

}  // namespace builtin::shader_compatibility::alpha_test
