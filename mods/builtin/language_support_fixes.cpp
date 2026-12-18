#include "language_support_fixes.h"

#include <algorithm>
#include <cerrno>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <dirent.h>
#include <fstream>
#include <map>
#include <memory>
#include <mutex>
#include <new>
#include <set>
#include <sstream>
#include <string>
#include <sys/stat.h>
#include <vector>

#include <android/log.h>
#include <bytehook.h>

#include "modding/hooks.h"
#include "modframework/mod_api.h"
#include "modframework/policy.h"
#include "modframework/runtime.h"
#include "modframework/thread_state.h"
#include "placeholder_repair.h"
#include "text_agreement.h"

namespace builtin::language_support_fixes {
namespace {

constexpr char kId[] = "builtin.language-support-fixes";
constexpr char kVersion[] = "1.0.2";
constexpr char kLogTag[] = "LanguageSupport";

constexpr std::uintptr_t kGetTextOffset = 0x00076C70;
constexpr std::uintptr_t kSetLanguageOffset = 0x00256518;
constexpr std::uintptr_t kLoadCsvFileOffset = 0x00251540;
constexpr std::uintptr_t kRglStringConstructorOffset = 0x0020DDF0;
constexpr std::uintptr_t kRglStringCopyConstructorOffset = 0x0020DE90;
constexpr std::uintptr_t kRglStringDestructorOffset = 0x0020DF1C;
constexpr std::uintptr_t kRglStringCharPointerOffset = 0x0020DFF4;
constexpr std::uintptr_t kRglStringAssignmentOffset = 0x0020E0D8;
constexpr std::uintptr_t kRglStringSameAsOffset = 0x0020E318;
constexpr std::uintptr_t kRglStringVectorGrowthOffset = 0x000B39BC;

constexpr std::uintptr_t kMainFolderOffset = 0x0044F2DB;
constexpr std::uintptr_t kPatchFolderOffset = 0x0044F4DB;
constexpr std::uintptr_t kModuleFolderOffset = 0x027857F4;

constexpr std::size_t kRootBufferSize = 512;
constexpr std::size_t kRglStringSize = 144;
constexpr std::size_t kBucketCount = 3571;
constexpr std::size_t kValueBucketsOffset = 0x0000A764;
constexpr std::size_t kLanguageOffset = 0x0001F6BC;
// Named for Russian; it only gates the engine's calls to subprocess_text_for_ru.
constexpr std::size_t kIsRussianOffset = 0x0001F74C;
constexpr std::size_t kMaximumPathLength = 4096;

// Keys the engine asks for that no language file has, in any language or on PC: the
// later Warband order menu (weapon usage, volley fire, rows) and the merchant's "not enough
// money". Without them the game shows "STR NOT FOUND: <key>". Loaded before every CSV, so
// any language file that has them wins.
struct DefaultText {
    const char* key;
    const char* text;
};

constexpr DefaultText kMissingEnglish[] = {
    {"ui_you_dont_have_enough_money", "You don't have enough money."},
    {"ui_change_accessories", "Change accessories"},
    {"ui_order_button_weapon_usage_orders", "Weapon usage orders"},
    {"ui_order_button_use_melee_weapons", "Use melee weapons"},
    {"ui_order_button_use_ranged_weapons", "Use ranged weapons"},
    {"ui_order_button_fire_at_my_command", "Fire at my command"},
    {"ui_order_button_all_fire_now", "All, fire now!"},
    {"ui_order_button_left_fire_now", "Left, fire now!"},
    {"ui_order_button_middle_fire_now", "Middle, fire now!"},
    {"ui_order_button_right_fire_now", "Right, fire now!"},
    {"ui_order_form_1_row", "Form 1 row"},
    {"ui_order_form_2_row", "Form 2 rows"},
    {"ui_order_form_3_row", "Form 3 rows"},
    {"ui_order_form_4_row", "Form 4 rows"},
    {"ui_order_form_5_row", "Form 5 rows"},
    {"ui_use_melee_weapons_e_", "%s, use melee weapons!"},
    {"ui_use_ranged_weapons_e_", "%s, use ranged weapons!"},
    {"ui_fire_at_my_command_e_", "%s, fire at my command!"},
    {"ui_all_fire_now_e_", "%s, fire now!"},
    {"ui_left_fire_now_e_", "%s, left side, fire now!"},
    {"ui_middle_fire_now_e_", "%s, middle, fire now!"},
    {"ui_right_fire_now_e_", "%s, right side, fire now!"},
    {"ui_form_1_row_e_", "%s, form 1 row!"},
    {"ui_form_2_row_e_", "%s, form 2 rows!"},
    {"ui_form_3_row_e_", "%s, form 3 rows!"},
    {"ui_form_4_row_e_", "%s, form 4 rows!"},
    {"ui_form_5_row_e_", "%s, form 5 rows!"},
};

static_assert(sizeof(void*) == sizeof(std::uint32_t),
              "the language support fixes require the ARM32 game ABI");

struct RglStringVector {
    std::uint8_t* begin;
    std::uint8_t* end;
    std::uint8_t* capacity;
};
static_assert(sizeof(RglStringVector) == 12, "unexpected game vector layout");

struct alignas(4) RglStringStorage {
    std::uint8_t bytes[kRglStringSize];
};
static_assert(sizeof(RglStringStorage) == kRglStringSize,
              "unexpected game string storage size");

using RglStringConstructor = void (*)(void*, const char*);
using RglStringCopyConstructor = void (*)(void*, const void*);
using RglStringDestructor = void (*)(void*);
using RglStringCharPointer = const char* (*)(const void*);
using RglStringAssignment = void (*)(void*, const void*);
using RglStringSameAs = int (*)(const void*, const void*);
using RglStringVectorGrowth = void (*)(RglStringVector*, const void*);

RglStringConstructor g_string_constructor = nullptr;
RglStringCopyConstructor g_string_copy_constructor = nullptr;
RglStringDestructor g_string_destructor = nullptr;
RglStringCharPointer g_string_char_pointer = nullptr;
RglStringAssignment g_string_assignment = nullptr;
RglStringSameAs g_string_same_as = nullptr;
RglStringVectorGrowth g_string_vector_growth = nullptr;

char* g_main_folder = nullptr;
char* g_patch_folder = nullptr;
void* g_module_folder = nullptr;
char g_selected_language[16] = "en";
std::map<std::string, std::string> g_item_materials;
void* g_original_set_language = nullptr;
void* g_original_load_csv_file = nullptr;
void* g_original_get_text = nullptr;

struct StableTextEntry {
    RglStringStorage* value;
    std::uint64_t generation;
};

std::mutex g_stable_text_mutex;
std::map<std::string, StableTextEntry> g_stable_texts;
std::uint64_t g_stable_text_generation = 0;

struct LoadStatistics {
    std::size_t roots_scanned = 0;
    std::size_t files_loaded = 0;
    std::size_t rows_accepted = 0;
    std::size_t malformed_rows = 0;
    std::size_t rejected_rows = 0;
    std::size_t file_failures = 0;
    std::size_t root_failures = 0;
    std::size_t cache_sync_failures = 0;
    std::size_t placeholders_repaired = 0;
};

class DirectoryHandle {
public:
    explicit DirectoryHandle(DIR* value) : value_(value) {}
    ~DirectoryHandle() {
        if (value_ != nullptr) closedir(value_);
    }
    DirectoryHandle(const DirectoryHandle&) = delete;
    DirectoryHandle& operator=(const DirectoryHandle&) = delete;
    DIR* get() const { return value_; }

private:
    DIR* value_;
};

class GameString {
public:
    explicit GameString(const char* value) {
        g_string_constructor(&storage_, value);
        initialized_ = true;
    }
    ~GameString() {
        if (initialized_) g_string_destructor(&storage_);
    }
    GameString(const GameString&) = delete;
    GameString& operator=(const GameString&) = delete;
    void* get() { return &storage_; }

private:
    RglStringStorage storage_;
    bool initialized_ = false;
};

bool is_ascii_lower(char value) {
    return value >= 'a' && value <= 'z';
}

char ascii_lower(char value) {
    return value >= 'A' && value <= 'Z' ? static_cast<char>(value - 'A' + 'a') : value;
}

bool valid_language_code(const char* value) {
    if (value == nullptr) return false;
    const std::size_t length = strnlen(value, sizeof(g_selected_language));
    if (length < 2 || length >= sizeof(g_selected_language)) return false;
    std::size_t index = 0;
    while (index < length && is_ascii_lower(value[index])) ++index;
    if (index < 2 || index > 3) return false;
    if (index == length) return true;
    return value[index] == '-' && index + 3 == length &&
           is_ascii_lower(value[index + 1]) && is_ascii_lower(value[index + 2]);
}

std::string bounded_string(const char* value, std::size_t maximum_length) {
    if (value == nullptr) return {};
    const std::size_t length = strnlen(value, maximum_length);
    return length < maximum_length ? std::string(value, length) : std::string();
}

std::string append_path(const std::string& base, const std::string& child) {
    if (base.empty()) return {};
    if (base.back() == '/') return base + child;
    return base + '/' + child;
}

bool is_directory(const std::string& path) {
    struct stat information {};
    return lstat(path.c_str(), &information) == 0 && S_ISDIR(information.st_mode);
}

bool is_regular_file(const std::string& path) {
    struct stat information {};
    return lstat(path.c_str(), &information) == 0 && S_ISREG(information.st_mode);
}

bool ascii_equal_ignoring_case(const char* left, const char* right) {
    if (left == nullptr || right == nullptr) return false;
    while (*left != '\0' && *right != '\0') {
        if (ascii_lower(*left) != ascii_lower(*right)) return false;
        ++left;
        ++right;
    }
    return *left == *right;
}

bool csv_extension(const std::string& name) {
    if (name.size() < 4) return false;
    const std::size_t offset = name.size() - 4;
    return name[offset] == '.' && ascii_lower(name[offset + 1]) == 'c' &&
           ascii_lower(name[offset + 2]) == 's' && ascii_lower(name[offset + 3]) == 'v';
}

std::string resolve_language_directory(const std::string& root, const char* language) {
    std::string languages = append_path(root, "languages");
    if (!is_directory(languages)) {
        DirectoryHandle root_directory(opendir(root.c_str()));
        if (root_directory.get() == nullptr) return {};
        std::vector<std::string> matches;
        while (const dirent* entry = readdir(root_directory.get())) {
            if (entry->d_name[0] == '.' ||
                !ascii_equal_ignoring_case(entry->d_name, "languages")) {
                continue;
            }
            const std::string candidate = append_path(root, entry->d_name);
            if (is_directory(candidate)) matches.push_back(candidate);
        }
        if (matches.empty()) return {};
        std::sort(matches.begin(), matches.end());
        languages = matches.front();
    }
    const std::string exact = append_path(languages, language);
    if (is_directory(exact)) return exact;

    DirectoryHandle directory(opendir(languages.c_str()));
    if (directory.get() == nullptr) return {};
    std::vector<std::string> matches;
    while (const dirent* entry = readdir(directory.get())) {
        if (entry->d_name[0] == '.' ||
            !ascii_equal_ignoring_case(entry->d_name, language)) {
            continue;
        }
        const std::string candidate = append_path(languages, entry->d_name);
        if (is_directory(candidate)) matches.push_back(candidate);
    }
    if (matches.empty()) return {};
    std::sort(matches.begin(), matches.end());
    return matches.front();
}

bool vector_is_valid(const RglStringVector& vector) {
    if (vector.begin == nullptr) {
        return vector.end == nullptr && vector.capacity == nullptr;
    }
    const std::uintptr_t begin = reinterpret_cast<std::uintptr_t>(vector.begin);
    const std::uintptr_t end = reinterpret_cast<std::uintptr_t>(vector.end);
    const std::uintptr_t capacity = reinterpret_cast<std::uintptr_t>(vector.capacity);
    return end >= begin && capacity >= end &&
           (end - begin) % kRglStringSize == 0 &&
           (capacity - begin) % kRglStringSize == 0;
}

std::size_t vector_size(const RglStringVector& vector) {
    return (reinterpret_cast<std::uintptr_t>(vector.end) -
            reinterpret_cast<std::uintptr_t>(vector.begin)) / kRglStringSize;
}

void append_game_string(RglStringVector* vector, const void* value) {
    if (vector->end == vector->capacity) {
        g_string_vector_growth(vector, value);
        return;
    }
    g_string_copy_constructor(vector->end, value);
    vector->end += kRglStringSize;
}

bool synchronize_stable_text(const std::string& key, const void* value) noexcept {
    std::lock_guard<std::mutex> lock(g_stable_text_mutex);
    const auto found = g_stable_texts.find(key);
    if (found != g_stable_texts.end()) {
        g_string_assignment(found->second.value, value);
        found->second.generation = g_stable_text_generation;
    }
    return true;
}

void begin_stable_text_generation() {
    std::lock_guard<std::mutex> lock(g_stable_text_mutex);
    ++g_stable_text_generation;
}

std::size_t key_bucket(const std::string& key) {
    std::uint32_t hash = 0;
    for (const unsigned char byte : key) {
        hash = (hash * 59u + byte) % kBucketCount;
    }
    return hash;
}

bool insert_or_update(void* manager, const std::string& key, const std::string& value,
                      bool* cache_synchronized) {
    auto* const bytes = static_cast<std::uint8_t*>(manager);
    auto* const key_buckets = reinterpret_cast<RglStringVector*>(bytes);
    auto* const value_buckets =
        reinterpret_cast<RglStringVector*>(bytes + kValueBucketsOffset);
    const std::size_t bucket = key_bucket(key);
    RglStringVector& keys = key_buckets[bucket];
    RglStringVector& values = value_buckets[bucket];
    if (!vector_is_valid(keys) || !vector_is_valid(values) ||
        vector_size(keys) != vector_size(values)) {
        return false;
    }

    GameString game_key(key.c_str());
    GameString game_value(value.c_str());

    const std::size_t count = vector_size(keys);
    for (std::size_t index = 0; index < count; ++index) {
        void* const existing_key = keys.begin + index * kRglStringSize;
        if (g_string_same_as(existing_key, game_key.get()) != 0) {
            g_string_assignment(values.begin + index * kRglStringSize, game_value.get());
            *cache_synchronized = synchronize_stable_text(key, game_value.get());
            return true;
        }
    }

    append_game_string(&keys, game_key.get());
    append_game_string(&values, game_value.get());
    *cache_synchronized = synchronize_stable_text(key, game_value.get());
    return true;
}

void remove_optional_quotes(std::string* field) {
    if (field->size() >= 2 && field->front() == '"' && field->back() == '"') {
        *field = field->substr(1, field->size() - 2);
    }
}

// Localized names of troops, party templates, factions and items, by key: what text
// agreement knows about the names it declines.
using NameRows = std::map<std::string, std::string>;

bool starts_with(const std::string& value, const char* prefix) {
    return value.compare(0, std::strlen(prefix), prefix) == 0;
}

void load_csv(void* manager, const std::string& path, LoadStatistics* statistics,
              NameRows* names) {
    std::ifstream input(path, std::ios::binary);
    if (!input) return;
    ++statistics->files_loaded;

    std::string line;
    bool first_line = true;
    while (std::getline(input, line)) {
        if (first_line && line.size() >= 3 &&
            static_cast<unsigned char>(line[0]) == 0xEF &&
            static_cast<unsigned char>(line[1]) == 0xBB &&
            static_cast<unsigned char>(line[2]) == 0xBF) {
            line.erase(0, 3);
        }
        first_line = false;
        if (!line.empty() && line.back() == '\r') line.pop_back();
        if (line.empty()) continue;
        const std::size_t separator = line.find('|');
        if (separator == std::string::npos || separator == 0 ||
            line.find('\0') != std::string::npos) {
            ++statistics->malformed_rows;
            continue;
        }

        std::string key = line.substr(0, separator);
        std::string value = line.substr(separator + 1);
        remove_optional_quotes(&key);
        remove_optional_quotes(&value);
        // {С1}, {ｓ１}…: a variable typed in another script, which the engine prints as
        // UNRECOGNIZED TOKEN (placeholder_repair.cpp).
        statistics->placeholders_repaired += repair_placeholders(&value);
        if (key.empty()) {
            ++statistics->malformed_rows;
            continue;
        }
        bool cache_synchronized = true;
        if (!insert_or_update(manager, key, value, &cache_synchronized)) {
            ++statistics->rejected_rows;
            continue;
        }
        if (!cache_synchronized) ++statistics->cache_sync_failures;
        ++statistics->rows_accepted;
        if (starts_with(key, "trp_") || starts_with(key, "pt_") || starts_with(key, "fac_") ||
            starts_with(key, "itm_")) {
            (*names)[key] = value;
        }
    }
}

void load_language_root(void* manager, const std::string& root, const char* language,
                        LoadStatistics* statistics, NameRows* names) {
    ++statistics->roots_scanned;
    if (root.empty()) return;
    const std::string language_directory = resolve_language_directory(root, language);
    if (language_directory.empty() || language_directory.size() >= kMaximumPathLength) return;

    DirectoryHandle directory(opendir(language_directory.c_str()));
    if (directory.get() == nullptr) return;
    std::vector<std::string> files;
    while (const dirent* entry = readdir(directory.get())) {
        if (entry->d_name[0] == '.') continue;
        const std::string name(entry->d_name);
        // M&BTool's own files (LanguageFiles.kt) may sit beside the game's CSVs.
        if (!csv_extension(name) || ascii_equal_ignoring_case(name.c_str(), "launcher.csv") ||
            ascii_equal_ignoring_case(name.c_str(), "touch.csv")) continue;
        const std::string path = append_path(language_directory, name);
        if (path.size() < kMaximumPathLength && is_regular_file(path)) files.push_back(path);
    }
    std::sort(files.begin(), files.end());
    for (const std::string& file : files) load_csv(manager, file, statistics, names);
}

void load_language_pass(void* manager, const std::string& root, const char* language,
                        LoadStatistics* statistics, NameRows* names) {
    load_language_root(manager, root, language, statistics, names);
}

// ---- Text agreement --------------------------------------------------------------
//
// Bug: the engine passes final texts (widget texts, messages, overlay and context-menu
// lines, tutorial text, script strings, party labels) to
// Basic_game::subprocess_text_for_ru (0xb28d4) while the language manager's Russian byte
// is set, but the function is an empty stub on Android, as on PC Steam (only the 1C
// edition filled it). The stock Russian text's agreement markup (@Pr[{s4}], @R-[...],
// @I[n] @L[...]) shows raw, and no language can use it.
//
// Fix: the stub resolves the markup (text_agreement.h) for every language; the byte is set
// whatever the language, since it gates nothing else. Names' genders and animacy come from
// the module's troops (troops.txt female flag, _pl names) and the language's
// name_forms.txt in the module, patch and main folders.

constexpr std::uintptr_t kSubprocessTextOffset = 0x000B28D4;
constexpr std::size_t kMaximumTextLength = 65536;

void* g_original_subprocess_text = nullptr;
std::mutex g_grammar_mutex;
std::shared_ptr<const text_agreement::Grammar> g_grammar;

// Troop ids flagged female (tf_female, bit 0 of the fifth field of a troops.txt line).
std::set<std::string> female_troops(const std::string& module) {
    std::set<std::string> female;
    if (module.empty()) return female;
    std::ifstream input(append_path(module, "troops.txt"));
    std::string line;
    while (std::getline(input, line)) {
        if (line.compare(0, 4, "trp_") != 0) continue;
        std::istringstream fields(line);
        std::string id;
        std::string name;
        std::string plural;
        std::string image;
        unsigned long long flags = 0;
        if (fields >> id >> name >> plural >> image >> flags && (flags & 1) != 0) {
            female.insert(id);
        }
    }
    return female;
}

void add_names(text_agreement::Grammar* grammar, const NameRows& names,
               const std::set<std::string>& female) {
    using text_agreement::Gender;
    for (const auto& [key, name] : names) {
        const bool plural = key.size() > 3 && key.compare(key.size() - 3, 3, "_pl") == 0;
        const std::string id = plural ? key.substr(0, key.size() - 3) : key;
        const auto singular = names.find(id);
        // A plural spelled like its singular is a mass noun (Шерсть), not a plural.
        if (plural && singular != names.end() && singular->second == name) continue;
        text_agreement::NameFacts facts;
        if (starts_with(key, "trp_")) {
            facts.singular = female.count(id) != 0 ? Gender::kFeminine : Gender::kMasculine;
            facts.gender = plural ? Gender::kPlural : facts.singular;
            facts.animate = true;
            facts.person = !plural;
        } else if (starts_with(key, "pt_") || starts_with(key, "fac_")) {
            // In the plural these name groups of people (Степные налетчики, Преступники).
            if (grammar->spelled_gender(name, true) != Gender::kPlural) continue;
            facts.gender = Gender::kPlural;
            facts.animate = true;
        } else if (plural) {
            facts.gender = Gender::kPlural;
            if (singular != names.end()) facts.singular = grammar->spelled_gender(singular->second);
        } else {
            continue;
        }
        grammar->add_name(name, facts);
    }
}

std::shared_ptr<const text_agreement::Grammar> build_grammar(
    const NameRows& names, const std::string& module, const std::string& patch_root,
    const std::string& main_root) {
    auto grammar = std::make_shared<text_agreement::Grammar>(g_selected_language);
    // The module's forms first: the first form of a name wins.
    for (const std::string* root : {&module, &patch_root, &main_root}) {
        const std::string directory = resolve_language_directory(*root, g_selected_language);
        if (directory.empty()) continue;
        std::ifstream input(append_path(directory, "name_forms.txt"));
        std::string line;
        while (std::getline(input, line)) grammar->add_forms_line(line);
    }
    add_names(grammar.get(), names, female_troops(module));
    return grammar;
}

void replacement_subprocess_text(void*, void* text) {
    if (text == nullptr) return;
    const char* const characters = g_string_char_pointer(text);
    if (characters == nullptr || strnlen(characters, kMaximumTextLength) == kMaximumTextLength ||
        !text_agreement::has_markup(characters)) {
        return;
    }
    std::shared_ptr<const text_agreement::Grammar> grammar;
    {
        std::lock_guard<std::mutex> lock(g_grammar_mutex);
        grammar = g_grammar;
    }
    std::string result;
    if (grammar == nullptr || !grammar->apply(characters, &result)) return;
    GameString value(result.c_str());
    g_string_assignment(text, value.get());
}

int replacement_set_language(void* manager, const void*, bool) {
    if (manager == nullptr) return 0;
    auto* const bytes = static_cast<std::uint8_t*>(manager);
    void* const language = bytes + kLanguageOffset;
    GameString selected(g_selected_language);
    const bool changed = g_string_same_as(language, selected.get()) == 0;
    if (changed) g_string_assignment(language, selected.get());
    bytes[kIsRussianOffset] = 1;
    return changed ? 1 : 0;
}

void* replacement_get_text(void* manager, const void* key) {
    using GetText = void* (*)(void*, const void*);
    const auto original = reinterpret_cast<GetText>(g_original_get_text);
    if (manager == nullptr || key == nullptr || original == nullptr) return nullptr;

    const char* const key_characters = g_string_char_pointer(key);
    if (key_characters == nullptr) return original(manager, key);
    const std::size_t key_length = strnlen(key_characters, kMaximumPathLength);
    if (key_length == kMaximumPathLength) return original(manager, key);
    const std::string cache_key(key_characters, key_length);

    std::lock_guard<std::mutex> lock(g_stable_text_mutex);
    const auto found = g_stable_texts.find(cache_key);
    if (found != g_stable_texts.end() &&
        found->second.generation == g_stable_text_generation) {
        return found->second.value;
    }

    void* const source = original(manager, key);
    if (source == nullptr) return nullptr;
    if (found != g_stable_texts.end()) {
        g_string_assignment(found->second.value, source);
        found->second.generation = g_stable_text_generation;
        return found->second.value;
    }
    auto* const stable = new (std::nothrow) RglStringStorage;
    if (stable == nullptr) return source;
    g_string_copy_constructor(stable, source);
    g_stable_texts.emplace(cache_key, StableTextEntry{stable, g_stable_text_generation});
    return stable;
}

void replacement_load_csv_file(void* manager, const void* requested_root) {
    if (manager == nullptr || requested_root == nullptr) return;
    LoadStatistics statistics;
    const std::string root = bounded_string(
        g_string_char_pointer(requested_root), kMaximumPathLength);
    const std::string module = bounded_string(
        g_string_char_pointer(g_module_folder), kMaximumPathLength);
    if (!module.empty() && root == module) return;

    // load_language_csv_files and RestartCleanup clear the byte before loading; only the
    // stock loader set it again.
    static_cast<std::uint8_t*>(manager)[kIsRussianOffset] = 1;
    begin_stable_text_generation();
    for (const DefaultText& entry : kMissingEnglish) {
        bool cache_synchronized = true;
        insert_or_update(manager, entry.key, entry.text, &cache_synchronized);
    }
    const std::string main_root = bounded_string(g_main_folder, kRootBufferSize);
    const std::string patch_root = bounded_string(g_patch_folder, kRootBufferSize);
    NameRows names;
    load_language_pass(manager, main_root, "en", &statistics, &names);
    load_language_pass(manager, patch_root, "en", &statistics, &names);
    load_language_pass(manager, module, "en", &statistics, &names);
    if (std::strcmp(g_selected_language, "en") != 0) {
        load_language_pass(manager, main_root, g_selected_language, &statistics, &names);
        load_language_pass(manager, patch_root, g_selected_language, &statistics, &names);
        load_language_pass(manager, module, g_selected_language, &statistics, &names);
    }
    for (const auto& [key, name] : g_item_materials) {
        bool cache_synchronized = true;
        if (!insert_or_update(manager, key, name, &cache_synchronized)) ++statistics.rejected_rows;
        if (!cache_synchronized) ++statistics.cache_sync_failures;
    }
    if (g_original_subprocess_text != nullptr) {
        std::shared_ptr<const text_agreement::Grammar> grammar =
            build_grammar(names, module, patch_root, main_root);
        std::lock_guard<std::mutex> lock(g_grammar_mutex);
        g_grammar = std::move(grammar);
    }
    __android_log_print(
        ANDROID_LOG_INFO, kLogTag,
        "loaded language=%s roots=%zu files=%zu rows=%zu malformed=%zu rejected=%zu "
        "file_failures=%zu root_failures=%zu cache_sync_failures=%zu placeholders_repaired=%zu",
        g_selected_language, statistics.roots_scanned, statistics.files_loaded,
        statistics.rows_accepted, statistics.malformed_rows, statistics.rejected_rows,
        statistics.file_failures, statistics.root_failures,
        statistics.cache_sync_failures, statistics.placeholders_repaired);
}

bool resolve_game_abi(modframework::Runtime& runtime) {
    g_main_folder = static_cast<char*>(runtime.resolve_built_in_game_data(
        kId, modframework::kGameLibrary, kMainFolderOffset, kRootBufferSize));
    g_patch_folder = static_cast<char*>(runtime.resolve_built_in_game_data(
        kId, modframework::kGameLibrary, kPatchFolderOffset, kRootBufferSize));
    g_module_folder = runtime.resolve_built_in_game_data(
        kId, modframework::kGameLibrary, kModuleFolderOffset, kRglStringSize);
    g_string_constructor = reinterpret_cast<RglStringConstructor>(
        runtime.resolve_built_in_game_function(
            kId, modframework::kGameLibrary, kRglStringConstructorOffset));
    g_string_copy_constructor = reinterpret_cast<RglStringCopyConstructor>(
        runtime.resolve_built_in_game_function(
            kId, modframework::kGameLibrary, kRglStringCopyConstructorOffset));
    g_string_destructor = reinterpret_cast<RglStringDestructor>(
        runtime.resolve_built_in_game_function(
            kId, modframework::kGameLibrary, kRglStringDestructorOffset));
    g_string_char_pointer = reinterpret_cast<RglStringCharPointer>(
        runtime.resolve_built_in_game_function(
            kId, modframework::kGameLibrary, kRglStringCharPointerOffset));
    g_string_assignment = reinterpret_cast<RglStringAssignment>(
        runtime.resolve_built_in_game_function(
            kId, modframework::kGameLibrary, kRglStringAssignmentOffset));
    g_string_same_as = reinterpret_cast<RglStringSameAs>(
        runtime.resolve_built_in_game_function(
            kId, modframework::kGameLibrary, kRglStringSameAsOffset));
    g_string_vector_growth = reinterpret_cast<RglStringVectorGrowth>(
        runtime.resolve_built_in_game_function(
            kId, modframework::kGameLibrary, kRglStringVectorGrowthOffset));
    return g_main_folder != nullptr && g_patch_folder != nullptr &&
           g_module_folder != nullptr && g_string_constructor != nullptr &&
           g_string_copy_constructor != nullptr && g_string_destructor != nullptr &&
           g_string_char_pointer != nullptr && g_string_assignment != nullptr &&
           g_string_same_as != nullptr && g_string_vector_growth != nullptr;
}

// ---- Per-language textures -------------------------------------------------------
//
// Bug: rglTexture::init_Imp (0x2122e0) looks for a language's own copy of a
// texture flagged for it (core_textures.brf: font) with stat() on
// "Textures/languages/<language>/<name>", a path relative to the working
// directory, which the Android port never sets (the process runs in /). The
// probe always fails, so Chinese and Japanese draw their own glyph tables
// (Data/languages/<language>/font_data.xml, found from the patch folder) over
// the shared atlas Textures/font.dds: every glyph is cut from the wrong place.
// The loaders that follow read relative paths from the main folder.
//
// Fix: a relative path stat() cannot find is looked up in the main folder.

int language_stat(const char* path, struct stat* info);
using StatHook = modding::Hook<&language_stat>;

// ---- Per-language sounds ---------------------------------------------------------
//
// Bug: rglSound_manager::read_sound (0x20d7d8) builds only <main>Sounds/<file> in a
// 512-byte stack buffer, stat()s it and loads it (or keeps it, for streamed sounds). It
// ignores the module root it is passed and has no language rung. PC tries
// <module>Sounds/languages/<language>/<file>, <module>Sounds/<file>, then the same two
// under the install root.
//
// Fix: while read_sound runs, the stat() of that buffer is answered for the first of
// PC's paths that exists, written back into the buffer. Only directories that exist
// are probed, so a module without Sounds/ adds no file checks.

constexpr std::uintptr_t kReadSoundOffset = 0x0020D7D8;
constexpr std::size_t kSoundPathBufferSize = 0x200;

void* g_original_read_sound = nullptr;
struct ThreadState { bool reading_sound = false; };

struct SoundDirectories {
    std::string module;
    std::vector<std::string> ahead_of_main;
};
SoundDirectories g_sound_directories;
bool g_sound_directories_ready = false;
bool g_localized_audio = true;

bool directory_exists(const std::string& path) {
    struct stat information {};
    return stat(path.c_str(), &information) == 0 && S_ISDIR(information.st_mode);
}

bool file_exists(const std::string& path) {
    struct stat information {};
    return stat(path.c_str(), &information) == 0 && S_ISREG(information.st_mode);
}

// Called on the game thread only (module load).
const std::vector<std::string>& sound_directories(const std::string& main) {
    const std::string module = bounded_string(
        g_string_char_pointer(g_module_folder), kMaximumPathLength);
    if (g_sound_directories_ready && g_sound_directories.module == module) {
        return g_sound_directories.ahead_of_main;
    }
    const std::string language = std::string("languages/") + g_selected_language;
    std::vector<std::string> candidates;
    if (!module.empty()) {
        const std::string sounds = append_path(module, "Sounds");
        if (g_localized_audio) candidates.push_back(append_path(sounds, language));
        candidates.push_back(sounds);
    }
    if (g_localized_audio) candidates.push_back(append_path(append_path(main, "Sounds"), language));
    g_sound_directories = {module, {}};
    for (const std::string& directory : candidates) {
        if (directory_exists(directory)) g_sound_directories.ahead_of_main.push_back(directory);
    }
    g_sound_directories_ready = true;
    return g_sound_directories.ahead_of_main;
}

void localize_sound_path(const char* path) {
    if (g_main_folder == nullptr) return;
    const std::string main = bounded_string(g_main_folder, kRootBufferSize);
    const std::string prefix = main + "Sounds/";
    if (main.empty() || std::strncmp(path, prefix.c_str(), prefix.size()) != 0) return;
    const char* const file = path + prefix.size();
    for (const std::string& directory : sound_directories(main)) {
        const std::string candidate = append_path(directory, file);
        if (candidate.size() < kSoundPathBufferSize && file_exists(candidate)) {
            // The engine's own writable buffer, which it then loads.
            std::memcpy(const_cast<char*>(path), candidate.c_str(), candidate.size() + 1);
            return;
        }
    }
}

void* replacement_read_sound(void* manager, void* stream, const void* root, const int* index) {
    using ReadSound = void* (*)(void*, void*, const void*, const int*);
    auto& state = modframework::thread_state<ThreadState>();
    const bool previous = state.reading_sound;
    state.reading_sound = true;
    void* const result =
        reinterpret_cast<ReadSound>(g_original_read_sound)(manager, stream, root, index);
    state.reading_sound = previous;
    return result;
}

int language_stat(const char* path, struct stat* info) {
    auto& state = modframework::thread_state<ThreadState>();
    if (state.reading_sound && path != nullptr) localize_sound_path(path);
    const int result = StatHook::previous(path, info);
    if (result == 0 || path == nullptr || path[0] == '/' || path[0] == '\0' || errno != ENOENT ||
        g_main_folder == nullptr) {
        return result;
    }
    std::string absolute = bounded_string(g_main_folder, kRootBufferSize);
    if (absolute.empty() || absolute[0] != '/') {
        errno = ENOENT;
        return result;
    }
    if (absolute.back() != '/') absolute += '/';
    absolute += path;
    if (absolute.size() < kMaximumPathLength && StatHook::previous(absolute.c_str(), info) == 0) return 0;
    errno = ENOENT;
    return result;
}

// Import hooks are registered before the game library loads.
bool prepare() {
    const char* game = modframework::kGameLibrary;
    if (bytehook_get_mode() != BYTEHOOK_MODE_MANUAL || !modframework::import_target_allowed(game, "libc.so") ||
        !StatHook::install(game, "stat", "libc.so")) {
        modframework::log_built_in(kId, ANDROID_LOG_WARN,
                                   "stat import hook unavailable: languages keep the shared font texture");
    }
    return true;
}

bool activate() {
    modframework::Runtime& runtime = modframework::Runtime::instance();
    const char* configured = runtime.launcher_config_value(MF_LAUNCHER_CONFIG_GAME_LANGUAGE);
    if (!valid_language_code(configured)) configured = "en";
    std::memcpy(g_selected_language, configured, std::strlen(configured) + 1);
    if (const char* materials = runtime.launcher_config_value("language.item-materials")) {
        std::istringstream input(materials);
        for (std::string key, name; input >> key >> name;) g_item_materials.emplace(key, name);
    }
    const char* localized_audio = runtime.launcher_config_value("game.localized_audio");
    g_localized_audio = localized_audio == nullptr || std::strcmp(localized_audio, "0") != 0;
    if (!resolve_game_abi(runtime)) return false;

    if (!runtime.hook_built_in_function(
            kId, modframework::kGameLibrary, kGetTextOffset,
            reinterpret_cast<void*>(&replacement_get_text),
            &g_original_get_text)) {
        return false;
    }
    if (!runtime.hook_built_in_function(
            kId, modframework::kGameLibrary, kSetLanguageOffset,
            reinterpret_cast<void*>(&replacement_set_language),
            &g_original_set_language)) {
        return false;
    }
    if (!runtime.hook_built_in_function(
            kId, modframework::kGameLibrary, kLoadCsvFileOffset,
            reinterpret_cast<void*>(&replacement_load_csv_file),
            &g_original_load_csv_file)) {
        return false;
    }
    // Sounds are optional: without the stat import hook the rewrite never runs.
    if (!runtime.hook_built_in_function(
            kId, modframework::kGameLibrary, kReadSoundOffset,
            reinterpret_cast<void*>(&replacement_read_sound),
            &g_original_read_sound)) {
        modframework::log_built_in(kId, ANDROID_LOG_WARN,
                                   "read_sound hook unavailable: sounds stay unlocalized");
    }
    // Optional: without it agreement markup stays raw, as on stock Android.
    if (!runtime.hook_built_in_function(
            kId, modframework::kGameLibrary, kSubprocessTextOffset,
            reinterpret_cast<void*>(&replacement_subprocess_text),
            &g_original_subprocess_text)) {
        modframework::log_built_in(kId, ANDROID_LOG_WARN,
                                   "text agreement hook unavailable: markup stays raw");
    }
    const int active_hook_count =
        (g_original_get_text != nullptr ? 1 : 0) +
        (g_original_set_language != nullptr ? 1 : 0) +
        (g_original_load_csv_file != nullptr ? 1 : 0) +
        (g_original_read_sound != nullptr ? 1 : 0) +
        (g_original_subprocess_text != nullptr ? 1 : 0);
    __android_log_print(ANDROID_LOG_INFO, kLogTag,
                        "activated %d of 5 language hooks for %s",
                        active_hook_count, g_selected_language);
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

}  // namespace builtin::language_support_fixes
