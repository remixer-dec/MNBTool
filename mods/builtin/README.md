# Built-in fixes (reference)

Selected sources of M&BTool's built-in mods. Comments give the addresses, the expected instructions and why each change is made.

- `memory_fixes`, `gpu_resource_leak_fixes`: memory and GPU resources leaked during long sessions
- `flaw_audit_*`: defects in the game's own code
- `language_support_fixes`, `placeholder_repair`: texts no language file has, mistyped text variables
- `third_party_module_support`, `module_resource*`, `technique_aliases`, `bone_limit`,
  `resource_path.h`: module paths, resources, shader techniques and bone counts
- `saves*`, `save_writer.h`, `save_checksum.h`: block writer, verifier and crash-safe save slots
- `shadow_fixes`, `shadow_restore`, `shadow_window`: shadow map depth, lost shadows and tree shadows
- `character_shadows`: stretched, doubled, stuttering and blinking character shadows
- `shader_compatibility`, `shader_alpha_test.h`: undefined shader code and missing alpha test variants
- `crouching`: crouching in every module

They are written for the launcher's built-in runtime, so building them elsewhere needs some
adaptation.

This code can be used freely as a mod compatibility reference and on any other platforms.
