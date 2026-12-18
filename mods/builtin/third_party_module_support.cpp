#include "third_party_module_support.h"
#include "bone_limit.h"
#include "module_resource_merge.h"
#include "resource_path.h"
#include "technique_aliases.h"

#include <cstddef>
#include <cstdint>
#include <cstring>

#include <unistd.h>

#include <android/log.h>

#include "modframework/mod_api.h"
#include "modframework/policy.h"
#include "modframework/runtime.h"

namespace builtin::third_party_module_support {
namespace {

constexpr char kId[] = "builtin.third-party-module-support";
constexpr char kVersion[] = "1.0.4";

constexpr std::uintptr_t kDefaultModuleAssignmentOffset = 0x0025710C;
constexpr std::uintptr_t kSelectedModuleNameOffset = 0x02785884;
constexpr std::uintptr_t kRglStringAssignOffset = 0x0020E1A0;
constexpr std::uintptr_t kMainFolderOffset = 0x0044F2DB;
constexpr std::uintptr_t kPatchFolderOffset = 0x0044F4DB;
constexpr std::uintptr_t kRglStringCharPOffset = 0x0020DFF4;
constexpr std::uintptr_t kRglStringAppendOffset = 0x0020E70C;
constexpr std::uintptr_t kXmlDocumentConstructorOffset = 0x00238454;
constexpr std::uintptr_t kTexturePathOffset = 0x001DC130;
constexpr std::size_t kRootBufferSize = 512;
constexpr std::size_t kMaximumModuleDirectoryLength = 256;
// The texture loader's local char buffer is sp+0x168 through sp+0x267.
constexpr std::size_t kTexturePathCapacity = 256;
constexpr std::size_t kDataPathCapacity = 4096;

// bl rglString::operator=(char const*) at android_main+0x1d4.
constexpr std::uint8_t kExpectedAssignment[4] = {0x23, 0xDC, 0xFE, 0xEB};
constexpr std::uint8_t kNoOperation[4] = {0x00, 0x00, 0xA0, 0xE1};

// d3dx_create_texture_from_file: strcpy(buffer, main_folder); strcat(buffer, path).
constexpr std::uint32_t kExpectedTexturePath[] = {
    0xE1A00004,  // mov r0, r4
    0xEBF9D50E,  // bl strcpy@plt
    0xE1A00004,  // mov r0, r4
    0xE1A01005,  // mov r1, r5
    0xEBF9D529,  // bl strcat@plt
};

using RglStringAssign = void (*)(void* string, const char* value);
using RglStringCharP = const char* (*)(const void* string);
using RglStringAppend = void (*)(void* string, const void* suffix);
using XmlDocumentConstructor = void (*)(void* document, const char* path);

const char* g_module_directory = nullptr;
const char* g_main_folder = nullptr;
const char* g_patch_folder = nullptr;
RglStringAssign g_string_assign = nullptr;
RglStringCharP g_string_char_p = nullptr;
RglStringAppend g_string_append = nullptr;
XmlDocumentConstructor g_xml_document_constructor = nullptr;

bool valid_module_directory(const char* directory) {
    if (directory == nullptr) return false;
    const std::size_t length =
        strnlen(directory, kMaximumModuleDirectoryLength + 1);
    if (length == 0 || length > kMaximumModuleDirectoryLength ||
        (length == 1 && directory[0] == '.') ||
        (length == 2 && directory[0] == '.' && directory[1] == '.')) {
        return false;
    }
    for (std::size_t index = 0; index < length; ++index) {
        const unsigned char character = static_cast<unsigned char>(directory[index]);
        if (character < 0x20 || character == 0x7F || character == '/' || character == '\\') {
            return false;
        }
    }
    return true;
}

// Called only at the verified texture path-construction site, before the DDS
// loader sees the path. No global fopen/string hook or shared-root mutation.
char* copy_texture_path(char* destination, const char* path) {
    if (!detail::build_resource_path(destination, kTexturePathCapacity, g_main_folder, path)) {
        __android_log_print(ANDROID_LOG_ERROR, "ThirdPartyModules",
                            "texture path rejected: invalid-or-too-long");
    }
    return destination;
}

// These operands are Data/... or <main/patch root>Data/... . Only remove the
// known root from the module-local join; the original descriptor remains intact
// for the loader's later shared-data attempts.
const char* relative_data_path(const char* path) {
    if (path == nullptr) return nullptr;
    if (std::strncmp(path, "Data/", 5) == 0) return path;
    const char* const roots[] = {g_patch_folder, g_main_folder};
    for (const char* root : roots) {
        if (root == nullptr || root[0] != '/') continue;
        const std::size_t length = strnlen(root, kRootBufferSize);
        if (length == 0 || length == kRootBufferSize || root[length - 1] != '/') continue;
        if (std::strncmp(path, root, length) == 0 &&
            std::strncmp(path + length, "Data/", 5) == 0) {
            return path + length;
        }
    }
    return nullptr;
}

// Replaces append(file); char_p() only at the three skeleton/font module joins.
// Returning the game's own string storage preserves its document/string lifetime.
const char* append_module_data_path(void* directory, const void* file) {
    const char* relative = relative_data_path(g_string_char_p(file));
    if (relative == nullptr) {
        g_string_append(directory, file);
    } else {
        char joined[kDataPathCapacity];
        if (!detail::build_resource_path(
                joined, sizeof(joined), g_string_char_p(directory), relative)) {
            __android_log_print(ANDROID_LOG_ERROR, "ThirdPartyModules",
                                "module Data path rejected: invalid-or-too-long");
        }
        g_string_assign(directory, joined);
    }
    return g_string_char_p(directory);
}

// Only the existing shared fallback attempts reach this call. Keep a readable
// patch copy ahead of main; do not change the module/localized/default ordering
// or the original XML parsing and LoadFile failure handling.
void construct_shared_data_document(void* document, const void* file) {
    const char* path = g_string_char_p(file);
    const char* relative = relative_data_path(path);
    char patch_path[kDataPathCapacity];
    char main_path[kDataPathCapacity];
    if (relative != nullptr) {
        if (path[0] != '/' && detail::build_resource_path(
                patch_path, sizeof(patch_path), g_patch_folder, relative)) {
            path = patch_path;
        }
        if (access(path, R_OK) != 0 && detail::build_resource_path(
                main_path, sizeof(main_path), g_main_folder, relative) &&
            access(main_path, R_OK) == 0) {
            path = main_path;
        }
    }
    g_xml_document_constructor(document, path);
}

bool patch_data_loaders(modframework::Runtime& runtime, unsigned* applied_count) {
    struct JoinSite {
        std::uintptr_t offset;
        std::uint32_t expected[22];
        std::size_t bytes;
    };
    // Replace append + char_p and retain the following original instructions
    // through their first unconditional CMP. A native callout has no guest
    // NZCV result contract: the retained comparison defines every flag before
    // the patch returns to translated code. All continuation words stay at
    // their original PCs, including calls and PC-relative literal loads.
    constexpr JoinSite joins[] = {
        {0x00259908, {0xE1A00006, 0xE1A01005, 0xEBFED37D, 0xE1A00006, 0xEBFED1B5,
                     0xE28D6F46, 0xE1A01000, 0xE1A00006, 0xEBFF7AC9, 0xE1A00006,
                     0xE3A01000, 0xEBFF7B8E, 0xE3500000}, 52},
        {0x00251D18, {0xE1A00007, 0xE1A0100B, 0xEBFEF279, 0xE1A00007, 0xEBFEF0B1,
                     0xE28D5F4E, 0xE1A01000, 0xE1A00005, 0xEBFF99C5, 0xE1A00005,
                     0xE3A01000, 0xEBFF9A8A, 0xE3500000}, 52},
        {0x00251D60, {0xE1A00007, 0xE1A0100A, 0xEBFEF267, 0xE1A00007, 0xEBFEF09F,
                     0xE28D70F0, 0xE1A01000, 0xE1A00007, 0xEBFF99B3, 0xE28D0F4E,
                     0xE1A01007, 0xEBFF9A48, 0xE59F06CC, 0xE59F16CC, 0xE08F0000,
                     0xE59F26C8, 0xE7913000, 0xE7921000, 0xE2830008, 0xE58D00F0,
                     0xE59D0124, 0xE1500001}, 88},
    };
    for (const JoinSite& site : joins) {
        const std::uint32_t replacement[] = {
            site.expected[0], site.expected[1], 0xE28FE004, 0xE51FF004,
            static_cast<std::uint32_t>(reinterpret_cast<std::uintptr_t>(&append_module_data_path)),
            site.expected[5], site.expected[6], site.expected[7], site.expected[8],
            site.expected[9], site.expected[10], site.expected[11], site.expected[12],
            site.expected[13], site.expected[14], site.expected[15], site.expected[16],
            site.expected[17], site.expected[18], site.expected[19], site.expected[20], site.expected[21],
        };
        bool applied = false;
        if (!runtime.patch_built_in_bytes(
                kId, modframework::kGameLibrary, site.offset, site.expected,
                replacement, site.bytes, &applied)) return false;
        if (applied) ++*applied_count;
    }

    struct SharedSite {
        std::uintptr_t offset;
        std::uint32_t expected[6];
        std::uint32_t arguments[3];
    };
    // Replace descriptor.char_p() + TiXmlDocument(path) with the scoped fallback
    // constructor. Preserve r5/r7 = document and capture the descriptor first.
    constexpr SharedSite shared[] = {
        {0x00259940,
         {0xE1A00005, 0xEBFED1AA, 0xE28D50D0, 0xE1A01000, 0xE1A00005, 0xEBFF7ABE},
         {0xE1A01005, 0xE28D50D0, 0xE1A00005}},
        {0x00251DE0,
         {0xE1A0000B, 0xEBFEF082, 0xE28D70A8, 0xE1A01000, 0xE1A00007, 0xEBFF9996},
         {0xE1A0100B, 0xE28D70A8, 0xE1A00007}},
        {0x00251E54,
         {0xE1A0000A, 0xEBFEF065, 0xE28D7060, 0xE1A01000, 0xE1A00007, 0xEBFF9979},
         {0xE1A0100A, 0xE28D7060, 0xE1A00007}},
    };
    for (const SharedSite& site : shared) {
        const std::uint32_t replacement[] = {
            site.arguments[0], site.arguments[1], site.arguments[2],
            0xE28FE004, 0xE51FF004,
            static_cast<std::uint32_t>(reinterpret_cast<std::uintptr_t>(&construct_shared_data_document)),
        };
        bool applied = false;
        if (!runtime.patch_built_in_bytes(
                kId, modframework::kGameLibrary, site.offset, site.expected,
                replacement, sizeof(replacement), &applied)) return false;
        if (applied) ++*applied_count;
    }
    return true;
}

bool prepare() {
    g_module_directory = modframework::Runtime::instance().launcher_config_value(
        MF_LAUNCHER_CONFIG_GAME_MODULE_DIRECTORY);
    return valid_module_directory(g_module_directory);
}

bool activate() {
    modframework::Runtime& runtime = modframework::Runtime::instance();
    if (!valid_module_directory(g_module_directory)) return false;

    void* const selected_module_name = runtime.resolve_built_in_game_data(
        kId, modframework::kGameLibrary, kSelectedModuleNameOffset, 144);
    g_string_assign = reinterpret_cast<RglStringAssign>(
        runtime.resolve_built_in_game_function(
            kId, modframework::kGameLibrary, kRglStringAssignOffset));
    g_string_char_p = reinterpret_cast<RglStringCharP>(
        runtime.resolve_built_in_game_function(
            kId, modframework::kGameLibrary, kRglStringCharPOffset));
    g_string_append = reinterpret_cast<RglStringAppend>(
        runtime.resolve_built_in_game_function(
            kId, modframework::kGameLibrary, kRglStringAppendOffset));
    g_xml_document_constructor = reinterpret_cast<XmlDocumentConstructor>(
        runtime.resolve_built_in_game_function(
            kId, modframework::kGameLibrary, kXmlDocumentConstructorOffset));
    g_main_folder = static_cast<const char*>(runtime.resolve_built_in_game_data(
        kId, modframework::kGameLibrary, kMainFolderOffset, kRootBufferSize));
    g_patch_folder = static_cast<const char*>(runtime.resolve_built_in_game_data(
        kId, modframework::kGameLibrary, kPatchFolderOffset, kRootBufferSize));
    if (selected_module_name == nullptr || g_string_assign == nullptr ||
        g_string_char_p == nullptr || g_string_append == nullptr ||
        g_xml_document_constructor == nullptr || g_main_folder == nullptr ||
        g_patch_folder == nullptr) {
        return false;
    }

    // The game hasn't entered NativeActivity yet. Replace only the two path
    // copies, retaining the renderer, stack canary and DDS loading code.
    // ARM -> C call: LR skips the embedded address and resumes at 0x1dc144.
    // LDR pc also honors a Thumb function pointer's low bit if built in Thumb mode.
    static_assert(sizeof(void*) == 4, "texture call-site patch requires ARMv7");
    const std::uint32_t texture_path_patch[] = {
        0xE1A00004,  // mov r0, r4 (destination)
        0xE1A01005,  // mov r1, r5 (incoming path)
        0xE28FE004,  // add lr, pc, #4 -> 0x1dc144
        0xE51FF004,  // ldr pc, [pc, #-4] -> literal at 0x1dc140
        static_cast<std::uint32_t>(reinterpret_cast<std::uintptr_t>(&copy_texture_path)),
    };
    static_assert(sizeof(texture_path_patch) == sizeof(kExpectedTexturePath),
                  "texture patch must preserve the continuation");
    bool texture_patch_applied = false;
    if (!runtime.patch_built_in_bytes(
            kId, modframework::kGameLibrary, kTexturePathOffset,
            kExpectedTexturePath, texture_path_patch, sizeof(texture_path_patch),
            &texture_patch_applied)) {
        return false;
    }

    unsigned data_patches_applied = 0;
    if (!patch_data_loaders(runtime, &data_patches_applied)) return false;

    bool module_patch_applied = false;
    if (!runtime.patch_built_in_bytes(
            kId, modframework::kGameLibrary, kDefaultModuleAssignmentOffset,
            kExpectedAssignment, kNoOperation, sizeof(kExpectedAssignment),
            &module_patch_applied)) {
        return false;
    }
    if (module_patch_applied) g_string_assign(selected_module_name, g_module_directory);

    // PC base resources, missing loads, module priority, gamepad loads; shader
    // technique aliases; 32 bones. Each works alone; a failed one is reported.
    const bool resources = module_resource_merge::install(kId);
    const bool techniques = technique_aliases::install(kId);
    const bool bones = bone_limit::install(kId);
    __android_log_print(resources && techniques && bones ? ANDROID_LOG_INFO : ANDROID_LOG_ERROR, "ThirdPartyModules",
                        "selected module directory: %s; module selection=%d; texture paths=%d; Data patches=%u/6; "
                        "resources=%d techniques=%d bones=%d",
                        g_module_directory, module_patch_applied ? 1 : 0,
                        texture_patch_applied ? 1 : 0, data_patches_applied, resources ? 1 : 0,
                        techniques ? 1 : 0, bones ? 1 : 0);
    return true;
}

}  // namespace

bool register_with_framework() {
    return modframework::Runtime::instance().register_built_in({
        kId,
        kVersion,
        prepare,
        activate,
    });
}

}  // namespace builtin::third_party_module_support
