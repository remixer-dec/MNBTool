#include "technique_aliases.h"

#include <cstdint>
#include <cstring>
#include <mutex>
#include <string>
#include <unordered_map>
#include <vector>

#include "modframework/policy.h"
#include "modframework/runtime.h"
#include "modframework/thread_state.h"
#include "mods/builtin/module_resources.h"

// Shader techniques a module's shader records name but Android's shader set
// lacks (PC .fx effects). rglHLSLTechnique::restore (0x1fd180) asks
// rglOpenGL_effect::GetTechniqueByName (0x1eb400) for the technique, then for
// its _SHDW, _PRESHADED, _HDR, _ALPHATEST and _ALPHATESTSHDW variants; a base
// miss posts "Unable to get technique with name %s" and draws the surface with
// an unrelated program. On a miss the name is answered with a technique the
// set has, decided in this order (each candidate checked with the effect):
//  1. an alternative listed by the module's shader records using it (Android's
//     get_working_shader ignores them), as a technique or a shader's technique;
//  2. the stock technique under an extra effect: trailing _words dropped, then
//     one inner word (never skin/noskin, which change the vertex input);
//  3. what Android draws that kind of surface with (flags, foliage, grass,
//     water, ground, the world map, metal);
//  4. diffuse, or skin_diffuse for skinned names.
// Steps 1 and 2 take only a technique that samples no texture the asked one
// lacks (from the names' words: bump/dot3 normal map, specmap/specular specular
// map, envmap environment map); the material has no such texture, so the unit
// holds whatever was bound last. PW's nobump_nospec_noterraincolor shaders list
// specular_shader (specmap) as their alternative: red, view-dependent surfaces.
// They also keep what the vertex alpha means: multitex blends the two diffuse
// textures by it (dot3 would draw it as the layer's opacity: AWOIAF's
// parallax_ground_multitex ground was see-through, showing the sky or black),
// grass fades by distance (flora pops in, and Smooth Tree LOD fades vs_grass).
// The variant asked for is the alias's same variant. Only during a technique's
// restore (load and context reset): draw_postFX_node (0x1eaef8) asks too, and a
// missing post-FX technique must stay missing.
namespace builtin::technique_aliases {
namespace {

using module_resources::Kind;

constexpr std::uintptr_t kGetTechniqueOffset = 0x001EB400;  // rglOpenGL_effect::GetTechniqueByName(char const*)
constexpr std::uintptr_t kRestoreOffset = 0x001FD180;       // rglHLSLTechnique::restore(rglOpenGL_effect*)
// rglShader (0x350 bytes, rglShader::read 0x1ffe78).
constexpr std::size_t kShaderAlternativeCount = 0xAC;
constexpr std::size_t kShaderAlternatives = 0xB0;  // up to 3 rglStrings
constexpr std::size_t kShaderTechniqueName = 0x260;
constexpr std::size_t kShaderTechnique = 0x348;    // rglHLSLTechnique*
constexpr int kMaximumAlternatives = 3;
constexpr const char* kVariants[] = {"_ALPHATESTSHDW", "_ALPHATEST", "_PRESHADED", "_SHDW", "_HDR"};

struct Kindred {
    const char* words[6];
    const char* techniques[3];
};
// A word of the name -> techniques Android draws that kind of surface with.
constexpr Kindred kKinds[] = {
    {{"grass"}, {"grass"}},
    {{"flag", "banner", "pennon"}, {"diffuse"}},
    {{"flora", "tree", "trees", "leaf", "leaves", "plume"}, {"flora"}},
    {{"water", "waterfall", "river", "ocean", "sea"}, {"watermap"}},
    {{"multitex"}, {"dot3_multitex"}},
    {{"ground", "terrain", "bark", "parallax"}, {"dot3"}},
    {{"metal"}, {"envmap_metal"}},
};

using GetTechnique = std::uint32_t (*)(void* effect, const char* name);
using Restore = void (*)(void* technique, void* effect);

void* g_original_get_technique = nullptr;
void* g_original_restore = nullptr;
struct ThreadState { void* technique = nullptr; };
std::mutex g_mutex;
std::unordered_map<std::string, std::string> g_aliases;  // base name -> alias, "" for none

std::uint32_t lookup(void* effect, const std::string& name) {
    return reinterpret_cast<GetTechnique>(g_original_get_technique)(effect, name.c_str());
}

std::vector<std::string> split(const std::string& name) {
    std::vector<std::string> words;
    std::size_t start = 0;
    for (std::size_t at = 0; at <= name.size(); ++at) {
        if (at == name.size() || name[at] == '_') {
            words.push_back(name.substr(start, at - start));
            start = at + 1;
        }
    }
    return words;
}

std::string join(const std::vector<std::string>& words, std::size_t skip = SIZE_MAX) {
    std::string result;
    for (std::size_t index = 0; index < words.size(); ++index) {
        if (index == skip) continue;
        if (!result.empty()) result += '_';
        result += words[index];
    }
    return result;
}

bool skin_word(const std::string& word) { return word == "skin" || word == "noskin"; }

// Textures a technique samples besides the diffuse one, by its name's words.
constexpr unsigned kNormalMap = 1, kSpecularMap = 2, kEnvironmentMap = 4;
unsigned needs(const std::string& technique) {
    unsigned result = 0;
    for (const std::string& word : split(technique)) {
        if (word == "bump" || word == "dot3" || word == "normalmap") result |= kNormalMap;
        if (word == "specmap" || word == "specular") result |= kSpecularMap;
        if (word == "envmap") result |= kEnvironmentMap;
    }
    return result;
}

// What the vertex alpha means, by the name's words.
constexpr unsigned kBlendWeight = 1, kDistanceFade = 2;
unsigned alpha_use(const std::string& technique) {
    unsigned result = 0;
    for (const std::string& word : split(technique)) {
        if (word == "multitex") result |= kBlendWeight;
        if (word == "grass") result |= kDistanceFade;
    }
    return result;
}

// The set has `candidate`, it needs no texture beyond `allowed`, and it uses the
// vertex alpha as `base` does.
bool usable(void* effect, const std::string& candidate, unsigned allowed, unsigned alpha) {
    return (needs(candidate) & ~allowed) == 0 && alpha_use(candidate) == alpha && lookup(effect, candidate) != 0;
}

template <typename T>
T field(const void* base, std::size_t offset) {
    T value;
    std::memcpy(&value, static_cast<const std::uint8_t*>(base) + offset, sizeof(value));
    return value;
}

// Step 1: the technique's shader records and their alternatives.
std::string from_alternatives(void* effect, void* technique, unsigned allowed, unsigned alpha) {
    if (technique == nullptr) return {};
    // rglShader+0x348 holds a game pointer.
    const auto wanted = static_cast<std::uint32_t>(reinterpret_cast<std::uintptr_t>(technique) -
                                                   modframework::Runtime::instance().game_memory_base());
    const std::size_t count = module_resources::count(Kind::Shader);
    for (std::size_t index = 0; index < count; ++index) {
        auto* const shader = static_cast<std::uint8_t*>(module_resources::entry(Kind::Shader, index));
        if (field<std::uint32_t>(shader, kShaderTechnique) != wanted) continue;
        const int alternatives = field<std::int32_t>(shader, kShaderAlternativeCount);
        for (int slot = 0; slot < alternatives && slot < kMaximumAlternatives; ++slot) {
            const char* const alternative =
                module_resources::string_text(shader + kShaderAlternatives + slot * module_resources::kStringSize);
            if (alternative == nullptr || alternative[0] == '\0') continue;
            if (usable(effect, alternative, allowed, alpha)) return alternative;
            // A shader name: its technique.
            for (std::size_t other = 0; other < count; ++other) {
                auto* const candidate = static_cast<std::uint8_t*>(module_resources::entry(Kind::Shader, other));
                const char* const name = module_resources::name(candidate);
                if (name == nullptr || std::strcmp(name, alternative) != 0) continue;
                const char* const technique_name = module_resources::string_text(candidate + kShaderTechniqueName);
                if (technique_name != nullptr && usable(effect, technique_name, allowed, alpha)) return technique_name;
            }
        }
    }
    return {};
}

// Step 2: drop trailing words, then one inner word.
std::string from_name(void* effect, const std::vector<std::string>& words, unsigned allowed, unsigned alpha) {
    for (std::size_t keep = words.size() - 1; keep >= 1; --keep) {
        if (skin_word(words[keep])) break;
        const std::string candidate = join(std::vector<std::string>(words.begin(), words.begin() + keep));
        if (usable(effect, candidate, allowed, alpha)) return candidate;
    }
    for (std::size_t index = 1; index + 1 < words.size(); ++index) {
        if (skin_word(words[index])) continue;
        const std::string candidate = join(words, index);
        if (usable(effect, candidate, allowed, alpha)) return candidate;
    }
    return {};
}

// Steps 3 and 4.
std::string from_kind(void* effect, const std::vector<std::string>& words) {
    bool map = false, water = false, skinned = false;
    for (const std::string& word : words) {
        map = map || word == "map";
        water = water || word == "water";
        skinned = skinned || word == "skin";
    }
    if (map && lookup(effect, water ? "map_water" : "diffuse_map_bump") != 0) {
        return water ? "map_water" : "diffuse_map_bump";
    }
    for (const Kindred& kind : kKinds) {
        bool matches = false;
        for (const char* word : kind.words) {
            for (const std::string& part : words) matches = matches || (word != nullptr && part == word);
        }
        if (!matches) continue;
        for (const char* technique : kind.techniques) {
            if (technique != nullptr && lookup(effect, technique) != 0) return technique;
        }
    }
    const char* const last = skinned ? "skin_diffuse" : "diffuse";
    return lookup(effect, last) != 0 ? last : std::string();
}

std::string alias_for(ThreadState& state, void* effect, const std::string& base) {
    std::lock_guard<std::mutex> lock(g_mutex);
    const auto cached = g_aliases.find(base);
    if (cached != g_aliases.end()) return cached->second;
    const std::vector<std::string> words = split(base);
    const unsigned allowed = needs(base);
    const unsigned alpha = alpha_use(base);
    std::string alias = from_alternatives(effect, state.technique, allowed, alpha);
    if (alias.empty() && words.size() > 1) alias = from_name(effect, words, allowed, alpha);
    if (alias.empty()) alias = from_kind(effect, words);
    g_aliases.emplace(base, alias);
    return alias;
}

std::uint32_t replacement_get_technique(void* effect, const char* name) {
    const std::uint32_t found = lookup(effect, name != nullptr ? name : "");
    if (found != 0 || name == nullptr || name[0] == '\0') return found;
    auto& state = modframework::thread_state<ThreadState>();
    if (state.technique == nullptr) return found;
    std::string base = name;
    std::string variant;
    for (const char* suffix : kVariants) {
        const std::size_t length = std::strlen(suffix);
        if (base.size() > length && base.compare(base.size() - length, length, suffix) == 0) {
            variant = suffix;
            base.resize(base.size() - length);
            break;
        }
    }
    // A variant of a technique the set has is the engine's own business.
    if (!variant.empty() && lookup(effect, base) != 0) return 0;
    const std::string alias = alias_for(state, effect, base);
    return alias.empty() ? 0 : lookup(effect, alias + variant);
}

void replacement_restore(void* technique, void* effect) {
    auto& state = modframework::thread_state<ThreadState>();
    void* const previous = state.technique;
    state.technique = technique;
    reinterpret_cast<Restore>(g_original_restore)(technique, effect);
    state.technique = previous;
}

}  // namespace

bool install(const char* owner_id) {
    modframework::Runtime& runtime = modframework::Runtime::instance();
    return module_resources::resolve(owner_id) &&
           runtime.hook_built_in_function(owner_id, modframework::kGameLibrary, kGetTechniqueOffset,
                                          reinterpret_cast<void*>(&replacement_get_technique),
                                          &g_original_get_technique) &&
           runtime.hook_built_in_function(owner_id, modframework::kGameLibrary, kRestoreOffset,
                                          reinterpret_cast<void*>(&replacement_restore), &g_original_restore);
}

}  // namespace builtin::technique_aliases
