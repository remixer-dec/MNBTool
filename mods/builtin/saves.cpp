#include "saves.h"
#include "saves_api.h"
#include "saves_internal.h"

#include <algorithm>
#include <array>
#include <atomic>
#include <cerrno>
#include <chrono>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <ctime>
#include <mutex>
#include <string>
#include <type_traits>

#include <android/log.h>
#include <bytehook.h>
#include <fcntl.h>
#include <sys/stat.h>
#include <unistd.h>

#include "modding/hooks.h"
#include "modframework/game_folder.h"
#include "modframework/mod_api.h"
#include "modframework/policy.h"
#include "modframework/runtime.h"
#include "modframework/thread_state.h"
#include "mods/builtin/module_resources.h"
#include "mods/builtin/save_zip.h"

// Saves (builtin.saves): the one owner of the game's campaign save path.
// Always on while the mod runs (BUGS/HIGH_PRIORITY OTHER_11 and MEMORY_07): a
// save made while another one runs (the frame lock), a save transaction that is
// not crash-safe (sealed, synced, backup rotated), a loader that parses damaged
// files and never uses the backup, saves named with a Windows backslash instead
// of going to module folders, and the block writer and verifier
// (saves_writer.cpp). Each by its setting: the autosave slot policy (autosaves
// never replace a manual save), its label in the save list, the minimum time
// between town autosaves, and ZIP slot archives (AUTOSAVE_REARCHITECTURE_PLAN.md
// stage 2). Turned off, the game saves as stock.

namespace builtin::saves {
namespace {

constexpr char kId[] = "builtin.saves";
constexpr char kVersion[] = "1.0.2";
constexpr char kSlotsSetting[] = "autosave-slots";
constexpr char kLabelSetting[] = "autosave-label";
constexpr char kIntervalSetting[] = "autosave-interval";
constexpr char kArchiveSetting[] = "zip-saves";
constexpr std::int32_t kMaxIntervalMinutes = 120;

constexpr std::uintptr_t kSaveGameOffset = 0x00260014;      // int save_current_game(int slot, rglString* name)
constexpr std::uintptr_t kLoadingDoLoadOffset = 0x00309DB8;  // Loading_window::do_load(int& step, int&, rglString&)
constexpr std::uintptr_t kLoadStateOffset = 0x0030C1C8;      // void Game::load_state(rglIO_Stream&)
constexpr std::uintptr_t kRglErrorOffset = 0x002131CC;       // rgl_error(char const*, ...): logs, then exit(-1)
constexpr std::uintptr_t kRedirectOffset = 0x002760DC;       // Meeting_redirector::redirect(bool*)
constexpr std::uintptr_t kEscapeCheckOffset = 0x0030887C;    // Escape_window::check(float)
constexpr std::uintptr_t kDifficultyRatingOffset = 0x001A0A30;  // Game::update_average_difficulty_rating()
constexpr std::uintptr_t kSaveListOffset = 0x0029B31C;       // Load_save_window::build_save_game_data()
constexpr std::uintptr_t kPostMessageLineOffset = 0x0021ADA0;  // rglWindow_manager::post_message_line
constexpr std::uintptr_t kWindowManagerOffset = 0x003E6188;  // rgl_window_manager
constexpr std::uintptr_t kCurGameOffset = 0x007B1904;        // Game* cur_game (four-byte game address)
constexpr std::uintptr_t kAndroidApplicationOffset = 0x0044F2D4;  // android_app*
constexpr std::uintptr_t kSlotSeparatorOffset = 0x003AC9B0;  // '\' or '/' in "%s%s\sg%d%d.sav"
constexpr std::uintptr_t kBackupSeparatorOffset = 0x003AC85D;  // "%s%s\last_savegame_backup.sav"
constexpr std::uintptr_t kFrameMoveOffset = 0x0025861C;  // CMyD3DApplication::FrameMove
constexpr std::size_t kLoadingMode = 0x4;     // int, 1 = a saved game
constexpr std::int32_t kLoadSavedGame = 1;
constexpr std::size_t kLoadingFile = 0x1D8;   // rglString: the save's path
constexpr std::size_t kStreamCursor = 0xA4;   // rglIO_binary_stream: read position (eof() 0xc4224)
constexpr std::size_t kStreamLength = 0xB0;   // bytes in its buffer
constexpr std::size_t kGameSlot = 0x0;        // int: the slot saves without one go to
constexpr std::size_t kGameModule = 0xA0;     // rglString: the module (save folder) name
constexpr std::size_t kGameSaveMode = 0x708;  // int: 0 = realistic, autosaves on leaving encounters
constexpr std::size_t kAppActivity = 0xC;     // android_app::activity
constexpr std::size_t kActivityDataPath = 0x10;  // ANativeActivity::internalDataPath
constexpr int kSlots = 9;                     // the save window's slots, sg00..sg08
constexpr std::size_t kSlotEntryStride = 304;  // Load_save_window: one entry per slot
constexpr std::size_t kSlotEntryDate = 584;    // rglString: the day and time it shows
constexpr std::size_t kSlotEntryPresent = 728;  // int: the slot holds a save
constexpr std::int32_t kMessageRed = -52429;  // as the game's own save failure line
constexpr auto kOffFrameSaveWait = std::chrono::seconds(5);
constexpr off_t kMaxSaveBytes = 256 << 20;
constexpr char kNewGameFile[] = "new_game.sav";
constexpr char kBackupFile[] = "last_savegame_backup.sav";
constexpr char kTemporarySuffix[] = ".tmp";
constexpr char kRollbackSuffix[] = ".save-rollback";   // recovered by SavegameLayout before game startup
constexpr char kDamagedSuffix[] = ".damaged";  // not ".sav": no save list shows it
constexpr char kArchiveSuffix[] = ".zip";      // new_game.sav.zip: the archive being written
constexpr char kInflatedSuffix[] = ".inflated";  // the stock bytes of a slot archive, for the engine
constexpr std::uint32_t kMaxHeaderText = 4096;
constexpr std::uint32_t kListHeaderBytes = 64 << 10;  // the slot list reads the header only
constexpr int kArchiveLevel = 1;               // zlib's fastest

using SaveGame = int (*)(int slot, void* name);
using LoadingDoLoad = int (*)(void* window, int* step, int* argument, void* status);
using LoadState = void (*)(void* game, void* stream);
using RglError = void (*)(const char* format, const char* text);  // called with "%s" only
using Redirect = void (*)(void* redirector, bool* redirected);
using EscapeCheck = int (*)(void* window, float seconds);
using DifficultyRating = void* (*)(void* game);
using BuildSaveList = void (*)(void* window);
using PostMessageLine = void (*)(void* manager, const void* text, const std::int32_t* color, const bool* flag);
using FrameMove = int (*)(void* application);

const char* const g_owner = kId;
void* g_original_frame_move = nullptr;
void* g_original_save_game = nullptr;
void* g_original_do_load = nullptr;
void* g_original_load_state = nullptr;
void* g_original_redirect = nullptr;
void* g_original_escape_check = nullptr;
void* g_original_difficulty_rating = nullptr;
void* g_original_save_list = nullptr;
RglError g_rgl_error = nullptr;
PostMessageLine g_post_message_line = nullptr;
void* g_window_manager = nullptr;
const std::uint8_t* g_cur_game = nullptr;     // the variable, not the game
const std::uint8_t* g_android_application = nullptr;
const std::uint8_t* g_slot_separator = nullptr;
std::uintptr_t g_game_base = 0;
char g_error_text[512];  // game-visible, for rgl_error
std::string g_loading_file;
std::string g_load_stage;  // frame thread: the archive whose stock bytes check_save inflated
bool g_autosave_slots = false;  // every caller hook and slot lookup is in place
bool g_label_slot = false;  // "autosave-label" on and its readers in place
bool g_archive_reader = false;
bool g_archive_writes = false;
std::int64_t g_autosave_interval_ms = 0;  // 0: no wait, as without the mod
std::atomic<std::int64_t> g_last_timed_autosave_ms{0};

// Text the game reads: in game memory on every target.
struct GameText {
    std::uint8_t string[module_resources::kStringSize];
    std::int32_t color;
    bool flag;
    char text[512];
};
GameText* g_game_text = nullptr;
const char* g_autosave_label = "Autosave";
const char* g_no_slot_text = "Autosave skipped: no free save slot";

template <typename T>
T field(const void* base, std::size_t offset) {
    static_assert(!std::is_pointer_v<T>, "game pointers occupy four-byte slots");
    T value;
    std::memcpy(&value, static_cast<const std::uint8_t*>(base) + offset, sizeof(value));
    return value;
}

template <typename T>
void set_field(void* base, std::size_t offset, T value) {
    std::memcpy(static_cast<std::uint8_t*>(base) + offset, &value, sizeof(value));
}

std::uint8_t* game_address(std::uint32_t address) {
    return address == 0 ? nullptr : reinterpret_cast<std::uint8_t*>(g_game_base + address);
}

std::uint8_t* cur_game() {
    return g_cur_game != nullptr ? game_address(field<std::uint32_t>(g_cur_game, 0)) : nullptr;
}

std::int64_t real_time_ms() {
    timespec now {};
    clock_gettime(CLOCK_BOOTTIME, &now);  // counts while the phone sleeps
    return static_cast<std::int64_t>(now.tv_sec) * 1000 + now.tv_nsec / 1000000;
}

// The name after the last separator; stock saves are named "<module>\sgXY.sav".
const char* file_name(const char* path) {
    const char* name = path;
    for (const char* at = path; *at != '\0'; ++at) {
        if (*at == '/' || *at == '\\') name = at + 1;
    }
    return name;
}

bool named(const char* path, const char* name) {
    return path != nullptr && std::strcmp(file_name(path), name) == 0;
}

// The save window's slot a file name stands for ("sg00.sav".."sg08.sav"), else -1.
int slot_number(const char* name) {
    if (std::strlen(name) != 8 || name[0] != 's' || name[1] != 'g' || name[2] != '0' || std::strcmp(name + 4, ".sav") != 0)
        return -1;
    const int slot = name[3] - '0';
    return slot >= 0 && slot < kSlots ? slot : -1;
}

// ---- Texts ----------------------------------------------------------------------
//
// The slot label and the skipped-autosave line, by game language (the codes of the
// game's languages/ folders and the launcher's packs). English otherwise.

struct Texts {
    const char* language;
    const char* label;
    const char* no_slot;
};

constexpr Texts kTexts[] = {
    {"ar", "حفظ تلقائي", "تم تخطي الحفظ التلقائي: لا توجد خانة حفظ فارغة"},
    {"bn", "স্বয়ংক্রিয় সংরক্ষণ", "স্বয়ংক্রিয় সংরক্ষণ বাদ গেছে: কোনো খালি সেভ স্লট নেই"},
    {"cns", "自动存档", "已跳过自动存档：没有空闲的存档位"},
    {"cnt", "自動存檔", "已略過自動存檔：沒有空的存檔位"},
    {"cs", "Automatické uložení", "Automatické uložení vynecháno: žádná volná pozice"},
    {"cz", "Automatické uložení", "Automatické uložení vynecháno: žádná volná pozice"},
    {"de", "Autospeicherung", "Autospeicherung übersprungen: kein freier Speicherplatz"},
    {"el", "Αυτόματη αποθήκευση", "Η αυτόματη αποθήκευση παραλείφθηκε: καμία ελεύθερη θέση"},
    {"es", "Autoguardado", "Autoguardado omitido: no hay ninguna ranura libre"},
    {"fa", "ذخیره خودکار", "ذخیره خودکار انجام نشد: هیچ خانه خالی‌ای نیست"},
    {"fr", "Sauvegarde auto", "Sauvegarde auto ignorée : aucun emplacement libre"},
    {"he", "שמירה אוטומטית", "השמירה האוטומטית דולגה: אין משבצת פנויה"},
    {"hi", "स्वतः सेव", "स्वतः सेव छोड़ा गया: कोई खाली सेव स्लॉट नहीं"},
    {"hu", "Automatikus mentés", "Automatikus mentés kihagyva: nincs szabad mentési hely"},
    {"id", "Simpan otomatis", "Simpan otomatis dilewati: tidak ada slot kosong"},
    {"it", "Salvataggio automatico", "Salvataggio automatico saltato: nessuno slot libero"},
    {"ja", "オートセーブ", "オートセーブをスキップしました：空きスロットがありません"},
    {"ko", "자동 저장", "자동 저장 건너뜀: 빈 저장 슬롯 없음"},
    {"pl", "Autozapis", "Pominięto autozapis: brak wolnego miejsca zapisu"},
    {"pt", "Salvamento automático", "Salvamento automático ignorado: nenhum espaço livre"},
    {"ru", "Автосохранение", "Автосохранение пропущено: нет свободной ячейки"},
    {"th", "บันทึกอัตโนมัติ", "ข้ามการบันทึกอัตโนมัติ: ไม่มีช่องบันทึกว่าง"},
    {"tr", "Otomatik kayıt", "Otomatik kayıt atlandı: boş kayıt yuvası yok"},
    {"ur", "خودکار محفوظ", "خودکار محفوظ چھوڑ دیا گیا: کوئی خالی خانہ نہیں"},
    {"vi", "Tự động lưu", "Bỏ qua tự động lưu: không còn ô lưu trống"},
    {"zh", "自动存档", "已跳过自动存档：没有空闲的存档位"},
};

void choose_texts(const char* language) {
    if (language == nullptr) return;
    // "pt-br" and other regional codes use their language's texts.
    const std::size_t length = std::strcspn(language, "-_");
    for (const Texts& texts : kTexts) {
        if (std::strlen(texts.language) == length && std::strncmp(texts.language, language, length) == 0) {
            g_autosave_label = texts.label;
            g_no_slot_text = texts.no_slot;
            return;
        }
    }
}

void post_line(const char* text, std::int32_t color) {
    if (g_game_text == nullptr || g_post_message_line == nullptr || g_window_manager == nullptr) return;
    std::snprintf(g_game_text->text, sizeof(g_game_text->text), "%s", text);
    g_game_text->color = color;
    g_game_text->flag = false;
    module_resources::make_string(g_game_text->string, g_game_text->text);
    g_post_message_line(g_window_manager, g_game_text->string, &g_game_text->color, &g_game_text->flag);
    module_resources::destroy_string(g_game_text->string);
}

// ---- Files ----------------------------------------------------------------------

// Saves are streamed in chunks, never held whole: a large module's save (18 MiB
// for SOTT) can exceed the largest free block of the 32-bit game's heap, and
// the failed allocation aborted the game in the middle of a save (2026-11-04).
constexpr std::size_t kChunkBytes = 16 << 10;

using save_zip::read_at;
using save_zip::write_all;

bool sync_fd(int fd) {
    int result;
    do { result = ::fsync(fd); } while (result != 0 && errno == EINTR);
    return result == 0;
}

// Makes a rename in the folder holding path durable.
bool sync_folder(const char* path) {
    // The provider exposes document descriptors and rename, but no directory fd.
    if (game_folder::uses_document_provider(path)) return true;
    const char* const separator = std::strrchr(path, '/');
    const std::string folder = separator == nullptr ? "." :
        std::string(path, separator == path ? 1 : static_cast<std::size_t>(separator - path));
    const int fd = ::open(folder.c_str(), O_RDONLY | O_DIRECTORY | O_CLOEXEC);
    if (fd < 0) return false;
    const bool synced = sync_fd(fd) || errno == EINVAL || errno == EOPNOTSUPP;
    const bool closed = ::close(fd) == 0;
    return synced && closed;
}

enum class FilePresence { kMissing, kPresent, kError };

FilePresence file_presence(const char* path) {
    struct stat status {};
    if (::stat(path, &status) == 0) return S_ISREG(status.st_mode) ? FilePresence::kPresent : FilePresence::kError;
    return errno == ENOENT ? FilePresence::kMissing : FilePresence::kError;
}

bool replace_save_file(const char* from, const char* to, int (*move)(const char*, const char*)) {
    if (!game_folder::uses_document_provider(to)) return move(from, to) == 0;
    // DocumentsContract replacement deletes its destination before the rename.
    // Only move to vacant names so a failed move keeps a complete old copy.
    const std::string rollback = std::string(to) + kRollbackSuffix;
    auto active = file_presence(to);
    const auto parked = file_presence(rollback.c_str());
    if (active == FilePresence::kError || parked == FilePresence::kError) return false;
    if (parked == FilePresence::kPresent) {
        if (active == FilePresence::kMissing) {
            if (move(rollback.c_str(), to) != 0) return false;
            active = FilePresence::kPresent;
        } else if (::unlink(rollback.c_str()) != 0) {
            return false;
        }
    }
    if (active == FilePresence::kPresent && move(to, rollback.c_str()) != 0) return false;
    if (move(from, to) != 0) {
        if (active == FilePresence::kPresent && file_presence(to) == FilePresence::kMissing)
            move(rollback.c_str(), to);
        return false;
    }
    if (active == FilePresence::kPresent) ::unlink(rollback.c_str());
    return true;
}

// The first `limit` bytes of `from` (all of them with limit 0).
bool stage_copy(const char* from, const char* temporary, off_t limit = 0) {
    const int source = ::open(from, O_RDONLY | O_CLOEXEC);
    if (source < 0) return false;
    struct stat info {};
    const bool sized = ::fstat(source, &info) == 0 && S_ISREG(info.st_mode);
    const int fd = ::open(temporary, O_WRONLY | O_CREAT | O_TRUNC | O_CLOEXEC | O_NOFOLLOW, 0600);
    bool written = fd >= 0;
    std::uint64_t copied = 0;
    std::uint8_t chunk[kChunkBytes];
    const std::uint64_t wanted = limit > 0 ? static_cast<std::uint64_t>(limit) : static_cast<std::uint64_t>(info.st_size);
    while (written && (limit == 0 || copied < wanted)) {
        const std::size_t part = limit == 0 ? sizeof(chunk) : static_cast<std::size_t>(std::min<std::uint64_t>(sizeof(chunk), wanted - copied));
        const ssize_t count = ::read(source, chunk, part);
        if (count < 0 && errno == EINTR) continue;
        if (count == 0) break;
        written = count > 0 && write_all(fd, chunk, static_cast<std::size_t>(count));
        if (written) copied += static_cast<std::uint64_t>(count);
    }
    const bool source_closed = ::close(source) == 0;
    if (fd < 0) return false;
    written = written && source_closed && (!sized || copied == wanted) &&
              sync_fd(fd);
    const bool closed = ::close(fd) == 0;
    if (written && closed && sync_folder(temporary)) return true;
    ::unlink(temporary);
    return false;
}

bool copy_file(const char* from, const char* to, off_t limit = 0) {
    const std::string temporary = std::string(to) + kTemporarySuffix;
    if (!stage_copy(from, temporary.c_str(), limit)) return false;
    if (replace_save_file(temporary.c_str(), to, ::rename)) return sync_folder(to);
    ::unlink(temporary.c_str());
    return false;
}

bool is_archive(const char* path) {
    const int fd = ::open(path, O_RDONLY | O_CLOEXEC);
    if (fd < 0) return false;
    const bool archive = save_zip::is_archive(fd);
    ::close(fd);
    return archive;
}

// ---- Seal -----------------------------------------------------------------------
//
// Written after the data of each save the game installs. The game's loaders read
// only what the save describes, so they never reach it.

constexpr char kSealMagic[8] = {'M', 'B', 'S', 'E', 'A', 'L', '0', '1'};
constexpr std::size_t kSlotNameSize = 32;
// After the slot name's terminating zero: an autosave or forced save. Readers of
// the slot name stop at the zero.
constexpr std::size_t kSealTagAt = 24;
constexpr char kAutosaveTag[8] = {'a', 'u', 't', 'o', 's', 'a', 'v', 'e'};

struct Seal {
    char magic[8];
    std::uint32_t size;  // bytes before the seal
    std::uint32_t crc;   // CRC-32 (as zlib's) of those bytes
    char slot[kSlotNameSize];  // the slot's file name, e.g. "sg01.sav"; then the tag
};
static_assert(sizeof(Seal) == 48, "the seal layout is part of the save file");

constexpr std::array<std::uint32_t, 256> make_crc_table() {
    std::array<std::uint32_t, 256> table{};
    for (std::uint32_t value = 0; value < 256; ++value) {
        std::uint32_t crc = value;
        for (int bit = 0; bit < 8; ++bit) crc = (crc >> 1) ^ ((crc & 1) != 0 ? 0xEDB88320u : 0u);
        table[value] = crc;
    }
    return table;
}
constexpr std::array<std::uint32_t, 256> kCrcTable = make_crc_table();

// CRC-32 of the first size bytes of the file.
bool file_crc(int fd, std::uint32_t size, std::uint32_t* crc) {
    std::uint8_t chunk[kChunkBytes];
    std::uint32_t value = 0xFFFFFFFFu;
    for (std::uint32_t done = 0; done < size;) {
        const std::size_t count = std::min<std::size_t>(sizeof(chunk), size - done);
        if (!read_at(fd, chunk, count, done)) return false;
        for (std::size_t at = 0; at < count; ++at) value = kCrcTable[(value ^ chunk[at]) & 0xFF] ^ (value >> 8);
        done += static_cast<std::uint32_t>(count);
    }
    *crc = ~value;
    return true;
}

enum class SealState { kNone, kValid, kDamaged };

// kNone also when the file cannot be read: the game's own load reports that.
SealState seal_state(int fd, Seal* seal) {
    struct stat info {};
    SealState state = SealState::kNone;
    if (fstat(fd, &info) == 0 && info.st_size >= static_cast<off_t>(sizeof(Seal)) && info.st_size <= kMaxSaveBytes &&
        read_at(fd, seal, sizeof(Seal), info.st_size - static_cast<off_t>(sizeof(Seal))) &&
        std::memcmp(seal->magic, kSealMagic, sizeof(kSealMagic)) == 0) {
        const auto size = static_cast<std::uint32_t>(info.st_size - static_cast<off_t>(sizeof(Seal)));
        std::uint32_t crc = 0;
        if (seal->size != size) {
            state = SealState::kDamaged;
        } else {
            state = file_crc(fd, size, &crc) && crc == seal->crc ? SealState::kValid : SealState::kDamaged;
        }
    }
    return state;
}

// A save file's integrity, and the slot it was saved for (sealed saves and
// archives; empty otherwise). An archive is checked whole: directory, stream,
// size and CRC-32. Unsealed stock saves are kNone.
SealState save_state(const char* path, std::string* slot) {
    if (slot != nullptr) slot->clear();
    const int fd = ::open(path, O_RDONLY | O_CLOEXEC);
    if (fd < 0) return SealState::kNone;
    SealState state;
    if (save_zip::is_archive(fd)) {
        save_zip::Member member;
        state = save_zip::verify(fd, &member) ? SealState::kValid : SealState::kDamaged;
        if (state == SealState::kValid && slot != nullptr) *slot = member.name;
    } else {
        Seal seal{};
        state = seal_state(fd, &seal);
        if (state == SealState::kValid && slot != nullptr) slot->assign(seal.slot, strnlen(seal.slot, sizeof(seal.slot)));
    }
    ::close(fd);
    return state;
}

// Oversized saves retain the existing unsealed format. Any failed read, write,
// sync or close keeps the stage out of the active slot.
bool seal_file(const char* path, const char* slot, bool autosave) {
    const int fd = ::open(path, O_RDWR | O_APPEND | O_CLOEXEC);
    if (fd < 0) return false;
    struct stat info {};
    Seal seal{};
    bool ready = ::fstat(fd, &info) == 0 && S_ISREG(info.st_mode) && info.st_size > 0;
    if (ready && info.st_size <= kMaxSaveBytes - static_cast<off_t>(sizeof(Seal))) {
        std::memcpy(seal.magic, kSealMagic, sizeof(kSealMagic));
        seal.size = static_cast<std::uint32_t>(info.st_size);
        std::strncpy(seal.slot, slot, kSealTagAt - 1);
        if (autosave) std::memcpy(seal.slot + kSealTagAt, kAutosaveTag, sizeof(kAutosaveTag));
        ready = file_crc(fd, seal.size, &seal.crc) && write_all(fd, &seal, sizeof(seal));
    }
    ready = ready && sync_fd(fd);
    const bool closed = ::close(fd) == 0;
    return ready && closed && sync_folder(path);
}

// The stage as a slot archive: written at `archive` beside it, read back whole
// (directory, stream, size, CRC-32 of the bytes the save wrote), synced.
bool archive_stage(const char* stage, const char* archive, const char* slot, bool autosave) {
    const int source = ::open(stage, O_RDONLY | O_CLOEXEC);
    if (source < 0) return false;
    const int fd = ::open(archive, O_RDWR | O_CREAT | O_TRUNC | O_CLOEXEC | O_NOFOLLOW, 0600);
    save_zip::Written written;
    save_zip::Member member;
    bool ready = fd >= 0 && save_zip::write_archive(source, fd, slot, autosave, kArchiveLevel, &written) &&
                 sync_fd(fd) && save_zip::verify(fd, &member) && member.crc == written.crc &&
                 member.size == written.size && member.autosave == autosave && std::strcmp(member.name, slot) == 0;
    ::close(source);
    if (fd >= 0) ready = ::close(fd) == 0 && ready;
    ready = ready && sync_folder(archive);
    if (!ready) ::unlink(archive);
    return ready;
}

// Writes the archive's stock bytes (all of them with limit 0, checked whole; else
// the first `limit`) to `stage`.
bool inflate_stage(const char* archive, const char* stage, std::uint32_t limit) {
    const int fd = ::open(archive, O_RDONLY | O_CLOEXEC);
    if (fd < 0) return false;
    const int out = ::open(stage, O_WRONLY | O_CREAT | O_TRUNC | O_CLOEXEC | O_NOFOLLOW, 0600);
    save_zip::Member member;
    bool ready = out >= 0 && save_zip::read_member(fd, &member) &&
                 save_zip::inflate_member(fd, member, limit, [out](const std::uint8_t* data, std::size_t size) {
                     return write_all(out, data, size);
                 });
    ::close(fd);
    if (out >= 0) ready = ::close(out) == 0 && ready;
    if (!ready) ::unlink(stage);
    return ready;
}

// ---- Autosave slot ----------------------------------------------------------------
//
// An autosave never replaces a manual save. Autosaves (leaving an encounter in
// realistic saving, Meeting_redirector::redirect 0x2760dc; PC's auto_save script
// operation) and forced saves (the background save at 0x2575c0, Escape's Save &
// Quit) go to the slot holding the latest autosave, else to the first free slot
// of the save window. A slot is the autosave slot while its file carries the
// mark: the seal's tag after the slot name, or an archive's "autosave" comment,
// for its own slot name. A manual save to that slot drops the mark. With no
// marked and no free slot, the autosave is skipped with a red message line and
// nothing changes on disk. The game's current slot (Game+0, where quick saves
// and Escape's Save go) stays the one the player loaded or saved.

struct SlotMark {
    bool autosave = false;
    std::time_t modified = 0;
};

// Reads the mark only; damage is the load's business.
SlotMark read_mark(int fd, const char* name) {
    SlotMark mark;
    struct stat info {};
    if (::fstat(fd, &info) != 0) return mark;
    mark.modified = info.st_mtime;
    if (save_zip::is_archive(fd)) {
        save_zip::Member member;
        mark.autosave = save_zip::read_member(fd, &member) && member.autosave && std::strcmp(member.name, name) == 0;
    } else {
        Seal seal{};
        mark.autosave = info.st_size >= static_cast<off_t>(sizeof(Seal)) &&
                        read_at(fd, &seal, sizeof(Seal), info.st_size - static_cast<off_t>(sizeof(Seal))) &&
                        std::memcmp(seal.magic, kSealMagic, sizeof(kSealMagic)) == 0 &&
                        strnlen(seal.slot, kSealTagAt) < kSealTagAt && std::strcmp(seal.slot, name) == 0 &&
                        std::memcmp(seal.slot + kSealTagAt, kAutosaveTag, sizeof(kAutosaveTag)) == 0;
    }
    return mark;
}

// The newest marked slot, else -1.
int newest_mark(const std::array<SlotMark, kSlots>& marks) {
    int newest = -1;
    for (int slot = 0; slot < kSlots; ++slot) {
        if (marks[slot].autosave && (newest < 0 || marks[slot].modified > marks[newest].modified)) newest = slot;
    }
    return newest;
}

// "<personal folder>/Savegames/<module><separator>sgXY.sav", as save_current_game
// names it (fill_personal_savegames_filename 0xb35c8: the activity's data path).
bool slot_path(int slot, std::string* path) {
    const std::uint8_t* const game = cur_game();
    if (game == nullptr || g_android_application == nullptr || g_slot_separator == nullptr) return false;
    const std::uint8_t* const app = game_address(field<std::uint32_t>(g_android_application, 0));
    const std::uint8_t* const activity = app != nullptr ? game_address(field<std::uint32_t>(app, kAppActivity)) : nullptr;
    const char* const folder = activity != nullptr ?
        reinterpret_cast<const char*>(game_address(field<std::uint32_t>(activity, kActivityDataPath))) : nullptr;
    const char* const module = module_resources::string_text(game + kGameModule);
    if (folder == nullptr || module == nullptr || folder[0] == '\0' || module[0] == '\0') return false;
    char name[16];
    std::snprintf(name, sizeof(name), "sg%d%d.sav", slot / 10, slot % 10);
    *path = std::string(folder) + "/Savegames/" + module;
    *path += static_cast<char>(field<std::uint8_t>(g_slot_separator, 0));
    *path += name;
    return true;
}

// The autosave target: the newest marked slot, else the first free one; -1 when
// every slot holds a manual save or a slot cannot be looked at.
int autosave_slot() {
    std::array<SlotMark, kSlots> marks{};
    int free_slot = -1;
    for (int slot = 0; slot < kSlots; ++slot) {
        std::string path;
        if (!slot_path(slot, &path)) return -1;
        const int fd = ::open(path.c_str(), O_RDONLY | O_CLOEXEC);
        if (fd < 0) {
            if (errno == ENOENT && free_slot < 0) free_slot = slot;
            continue;  // anything else: taken
        }
        marks[slot] = read_mark(fd, file_name(path.c_str()));
        ::close(fd);
    }
    const int marked = newest_mark(marks);
    return marked >= 0 ? marked : free_slot;
}

// ---- Saving while the game runs a frame -----------------------------------------
//
// Bug: when the app goes to the background (APP_CMD_STOP), the glue's command
// handler (0x2571d0, call at 0x2575c0) saves the game with save_current_game
// (0x260014) on android_main. Its guard (0x2571f0) waits for the frame thread
// only when it already runs on it: main_thread_id is the frame thread's own id
// (Render3DEnvironment_thread writes it at 0x24ee48). And Run (0xcb688) starts
// each frame (0xcbaf0) before it polls commands (0xcb880), so the auto-save
// always runs while a frame updates the game. When that frame is saving too
// (the save menu, Escape's save and exit, the map and meeting autosaves), both
// write new_game.sav and rename it into the slot at once: the slot can end up
// with a valid header over a mixed body, which later fails to load ("Load
// error: Number of party_templates in file: ..., exceeds ...").
//
// The same auto-save can also run between two frames of a load
// (Loading_window), on a game that is only partly read, and write it to the
// current slot.
//
// Fix: each frame update holds g_frame_update, so the game's own saves run
// under it. A save from any other thread takes it first, waiting up to
// kOffFrameSaveWait for the frame to end, and is skipped if it does not; the
// next frame starts after that save. Nothing on the save path waits for the
// frame thread. Such a save is also skipped while a load is under way.

std::timed_mutex g_frame_update;
std::atomic<bool> g_loading{false};
struct SaveThreadState {
    int frame_updates = 0;  // nesting, so a nested update cannot lock itself out
    bool saving = false;
    bool write_failed = false;
    bool autosave = false;      // the save in progress marks its slot
    int redirects = 0;          // inside Meeting_redirector::redirect
    int scripted = 0;           // inside the auto_save script operation
    int escape_checks = 0;      // inside Escape_window::check
    bool quitting = false;      // that check ran Save & Quit's difficulty rating
    std::uint8_t* held_save_mode = nullptr;  // the game whose save mode a throttled redirect raised
    bool listing = false;       // inside Load_save_window::build_save_game_data
    bool in_do_load = false;    // inside Loading_window::do_load
    std::array<SlotMark, kSlots> marks{};
    std::string backup_slot;
    std::string backup_path;
};

enum class SaveKind { kManual, kTimed, kForced };

// Callers of save_current_game, told apart by what runs around them (the
// translated build has no return addresses): a slot from the save window is the
// player's; slot -1 is the background save off the frame thread, the town
// autosave inside the redirect, the script operation's, Save & Quit inside
// Escape's check after its difficulty rating, and otherwise a manual save to the
// current slot (Escape's Save, the quick-save keys).
SaveKind save_kind(const SaveThreadState& state, int slot) {
    if (slot >= 0) return SaveKind::kManual;
    if (state.frame_updates == 0) return SaveKind::kForced;
    if (state.scripted > 0 || state.redirects > 0) return SaveKind::kTimed;
    if (state.escape_checks > 0 && state.quitting) return SaveKind::kForced;
    return SaveKind::kManual;
}

int save(SaveThreadState& state, int slot, void* name, bool autosave) {
    state.saving = true;
    state.write_failed = false;
    state.autosave = autosave;
    state.backup_slot.clear();
    state.backup_path.clear();
    // A throttled redirect raised the save mode to skip its own autosave; a save
    // inside it still writes the real one.
    std::uint8_t* const held = state.held_save_mode != nullptr && state.held_save_mode == cur_game() ?
        state.held_save_mode : nullptr;
    if (held != nullptr) set_field<std::int32_t>(held, kGameSaveMode, 0);
    const int result = reinterpret_cast<SaveGame>(g_original_save_game)(slot, name);
    if (held != nullptr && held == cur_game()) set_field<std::int32_t>(held, kGameSaveMode, 1);
    state.saving = false;
    state.autosave = false;
    return result;
}

void note_timed_autosave(SaveKind kind, int result) {
    if (kind == SaveKind::kTimed && result == 0) g_last_timed_autosave_ms.store(real_time_ms(), std::memory_order_relaxed);
}

int save_by_kind(SaveThreadState& state, int slot, void* name) {
    const SaveKind kind = save_kind(state, slot);
    if (kind == SaveKind::kManual) return save(state, slot, name, false);
    if (kind == SaveKind::kTimed && !autosave_due()) return -1;
    std::uint8_t* const game = cur_game();
    if (game == nullptr || !g_autosave_slots) {
        // Autosave slots off: the stock target, the current slot.
        const int result = save(state, slot, name, false);
        note_timed_autosave(kind, result);
        return result;
    }
    const int target = autosave_slot();
    if (target < 0) {
        modframework::log_built_in(g_owner, ANDROID_LOG_WARN, "%s save skipped: no autosave or free slot",
                                   kind == SaveKind::kTimed ? "autosave" : "forced");
        post_line(g_no_slot_text, kMessageRed);
        return -1;
    }
    const std::int32_t current = field<std::int32_t>(game, kGameSlot);
    const int result = save(state, target, name, true);
    if (cur_game() == game) set_field<std::int32_t>(game, kGameSlot, current);
    note_timed_autosave(kind, result);
    return result;
}

int replacement_save_game(int slot, void* name) {
    auto& state = modframework::thread_state<SaveThreadState>();
    if (state.saving) {
        modframework::log_built_in(g_owner, ANDROID_LOG_WARN, "save skipped: a save is already in progress on this thread");
        return -1;
    }
    if (state.frame_updates > 0) return save_by_kind(state, slot, name);
    std::unique_lock<std::timed_mutex> frame(g_frame_update, kOffFrameSaveWait);
    if (!frame.owns_lock()) {
        modframework::log_built_in(g_owner, ANDROID_LOG_WARN, "save skipped: a game frame did not end in %lld s",
                                   static_cast<long long>(kOffFrameSaveWait.count()));
        return -1;
    }
    if (g_loading.load(std::memory_order_acquire)) {
        modframework::log_built_in(g_owner, ANDROID_LOG_WARN, "save skipped: a game is loading");
        return -1;
    }
    return save_by_kind(state, slot, name);
}

// Realistic saving autosaves when an encounter ends (redirect 0x2760dc: after
// finalize_meta_mission, "ui_autosaving" then save_current_game(-1) while
// Game+0x708 is 0). Within two minutes of the last such autosave the redirect
// runs with that mode raised, so neither the line nor the save happens; any
// save inside still writes the real mode (save above).
void replacement_redirect(void* redirector, bool* redirected) {
    auto& state = modframework::thread_state<SaveThreadState>();
    std::uint8_t* const game = cur_game();
    const bool hold = game != nullptr && state.held_save_mode == nullptr &&
                      field<std::int32_t>(game, kGameSaveMode) == 0 && !autosave_due();
    if (hold) {
        set_field<std::int32_t>(game, kGameSaveMode, 1);
        state.held_save_mode = game;
    }
    ++state.redirects;
    reinterpret_cast<Redirect>(g_original_redirect)(redirector, redirected);
    --state.redirects;
    if (hold) {
        if (cur_game() == game) set_field<std::int32_t>(game, kGameSaveMode, 0);
        state.held_save_mode = nullptr;
    }
}

// Escape_window::check 0x30887c: Save & Quit rates the difficulty, then saves;
// Save saves without it; Quit rates it and saves nothing.
int replacement_escape_check(void* window, float seconds) {
    auto& state = modframework::thread_state<SaveThreadState>();
    ++state.escape_checks;
    state.quitting = false;
    const int result = reinterpret_cast<EscapeCheck>(g_original_escape_check)(window, seconds);
    --state.escape_checks;
    state.quitting = false;
    return result;
}

void* replacement_difficulty_rating(void* game) {
    auto& state = modframework::thread_state<SaveThreadState>();
    if (state.escape_checks > 0) state.quitting = true;
    return reinterpret_cast<DifficultyRating>(g_original_difficulty_rating)(game);
}

// ---- Save transaction -----------------------------------------------------------
//
// Bug: save_current_game writes new_game.sav, checks it by reading it back, then
// runs remove(backup), rename(slot -> backup) and rename(new_game.sav -> slot)
// (0x2608ac, 0x2608d8, 0x2608fc). Nothing is synced, so after a power loss or a
// system crash the slot can name data that never reached the storage; and an
// exit between the two renames leaves no slot, only the backup, which the game
// never loads.
//
// Seal the new stage and prepare a synced copy of the active slot first.
// Publish the backup only once the new slot is installed. Until then an
// interruption leaves the existing backup available for recovery.
//
// With "zip-saves" on (and the archive readers below active), the verified stage
// becomes a slot archive instead of being sealed: written beside it, read back
// whole, synced, then installed through the same steps; the stage is removed.

int save_remove(const char* path);
int save_rename(const char* from, const char* to);
FILE* save_fopen(const char* path, const char* mode);
using RemoveHook = modding::Hook<&save_remove>;
using RenameHook = modding::Hook<&save_rename>;
using FopenHook = modding::Hook<&save_fopen>;

int save_remove(const char* path) {
    auto& state = modframework::thread_state<SaveThreadState>();
    if (state.saving && named(path, kBackupFile)) return 0;  // replaced whole by the next step
    return RemoveHook::previous(path);
}

long long save_elapsed(std::chrono::steady_clock::time_point start) {
    return static_cast<long long>(std::chrono::duration_cast<std::chrono::microseconds>(
        std::chrono::steady_clock::now() - start).count());
}

int fail_install(const char* reason) {
    modframework::log_built_in(g_owner, ANDROID_LOG_WARN, "save install failed: %s", reason);
    errno = EIO;
    return -1;
}

int save_rename(const char* from, const char* to) {
    auto& state = modframework::thread_state<SaveThreadState>();
    if (!state.saving || from == nullptr || to == nullptr) return RenameHook::previous(from, to);
    if (state.write_failed && (named(to, kBackupFile) || named(from, kNewGameFile))) {
        errno = EIO;
        return -1;
    }
    if (named(to, kBackupFile)) {
        state.backup_slot = from;
        state.backup_path = to;
        return 0;
    }
    if (!named(from, kNewGameFile)) return RenameHook::previous(from, to);
    if (state.backup_slot != to || state.backup_path.empty()) return fail_install("backup slot mismatch");

    auto started = std::chrono::steady_clock::now();
    const bool archived = g_archive_writes;
    const std::string staged = archived ? std::string(from) + kArchiveSuffix : std::string(from);
    if (archived ? !archive_stage(from, staged.c_str(), file_name(to), state.autosave)
                 : !seal_file(from, file_name(to), state.autosave)) {
        return fail_install(archived ? "stage archive, check or sync" : "stage seal or sync");
    }
    const auto seal_us = save_elapsed(started);
    started = std::chrono::steady_clock::now();
    const auto destination = file_presence(to);
    std::string backup_stage;
    bool ready = destination != FilePresence::kError;
    if (ready && destination == FilePresence::kPresent) {
        const auto old_slot = save_state(to, nullptr);
        const bool can_replace_backup = old_slot == SealState::kValid ||
            (old_slot == SealState::kNone && save_state(state.backup_path.c_str(), nullptr) != SealState::kValid);
        if (can_replace_backup) {
            backup_stage = state.backup_path + kTemporarySuffix;
            ready = stage_copy(to, backup_stage.c_str());
            if (!ready) backup_stage.clear();
        }
    }
    if (!ready) {
        if (archived) ::unlink(staged.c_str());
        return fail_install(destination == FilePresence::kError ? "slot lookup" : "backup copy or sync");
    }
    auto backup_us = save_elapsed(started);
    started = std::chrono::steady_clock::now();
    if (!replace_save_file(staged.c_str(), to, RenameHook::previous) || !sync_folder(to)) {
        if (archived) ::unlink(staged.c_str());
        return fail_install("slot move or sync");
    }
    if (archived) ::unlink(from);  // the archive holds its bytes
    const auto install_us = save_elapsed(started);

    started = std::chrono::steady_clock::now();
    const bool published = backup_stage.empty() ||
        (replace_save_file(backup_stage.c_str(), state.backup_path.c_str(), ::rename) &&
         sync_folder(state.backup_path.c_str()));
    backup_us += save_elapsed(started);
    modframework::log_built_in(g_owner, published ? ANDROID_LOG_INFO : ANDROID_LOG_WARN,
                               "save commit: format=%s slot=%s seal_us=%lld backup_us=%lld install_us=%lld backup=%s",
                               archived ? "zip" : "sealed", state.autosave ? "autosave" : "manual", seal_us, backup_us,
                               install_us, !published ? "publish_failed" : backup_stage.empty() ? "retained" : "rotated");
    // The slot has already committed. A failed backup publication leaves its
    // predecessor or rollback copy, and any unpublished stage for recovery.
    return 0;
}

// ---- Reading slot archives ------------------------------------------------------
//
// The engine opens saves with fopen "rb": the slot list (build_save_game_data
// 0x29b31c reads each slot whole, then parses the header) and the load
// (Loading_window::do_load 0x309db8 reads the file into its buffer). For a slot
// archive both get an ordinary file with the stock bytes, `<save>.inflated`
// in the app's own folder, removed once opened: the list its first 64 KiB, the
// load all of them, checked whole before check_save lets the load parse anything.
// Not beside the archive: with saves on shared storage Savegames links to a FUSE
// folder, where a file removed while open stops reading part way. Every
// other open (the main menu's slot probe compile_save_games, which only tests
// that a slot exists) sees the archive as it is. The list also reads each
// slot's autosave mark here, and labels the autosave slot's date line.

// "<app folder>/<save>.inflated": the folder holding Savegames, as the engine names
// every save path (beside the archive for any other path).
std::string stage_path(const std::string& path) {
    const std::size_t folder = path.rfind("/Savegames/");
    if (folder == std::string::npos) return path + kInflatedSuffix;
    return path.substr(0, folder + 1) + file_name(path.c_str()) + kInflatedSuffix;
}

void discard_load_stage() {
    if (g_load_stage.empty()) return;
    ::unlink(stage_path(g_load_stage).c_str());
    g_load_stage.clear();
}

// Frame thread, from check_save: the stage the load's fopen opens.
bool stage_load(const char* path) {
    discard_load_stage();
    if (!inflate_stage(path, stage_path(path).c_str(), 0)) return false;
    g_load_stage = path;
    return true;
}

FILE* save_fopen(const char* path, const char* mode) {
    if (path == nullptr || mode == nullptr || mode[0] != 'r' || std::strchr(mode, '+') != nullptr)
        return FopenHook::previous(path, mode);
    auto& state = modframework::thread_state<SaveThreadState>();
    const int slot = state.listing ? slot_number(file_name(path)) : -1;
    const bool loading = state.in_do_load && g_loading_file == path;
    if (slot < 0 && !loading) return FopenHook::previous(path, mode);

    const int fd = ::open(path, O_RDONLY | O_CLOEXEC);
    if (fd < 0) return FopenHook::previous(path, mode);
    if (slot >= 0) state.marks[slot] = read_mark(fd, file_name(path));
    const bool archive = save_zip::is_archive(fd);
    ::close(fd);
    if (!archive || !g_archive_reader) return FopenHook::previous(path, mode);

    const std::string stage = stage_path(path);
    const bool staged = (loading && g_load_stage == path) ||
                        inflate_stage(path, stage.c_str(), loading ? 0 : kListHeaderBytes);
    if (loading) g_load_stage.clear();
    if (!staged) {
        modframework::log_built_in(g_owner, ANDROID_LOG_WARN, "save archive unreadable: %s", file_name(path));
        // The list shows it as an incompatible save; a load fails to open it.
        if (!loading) return FopenHook::previous(path, mode);
        errno = EIO;
        return nullptr;
    }
    FILE* const file = FopenHook::previous(stage.c_str(), mode);
    ::unlink(stage.c_str());
    return file;
}

void replacement_save_list(void* window) {
    auto& state = modframework::thread_state<SaveThreadState>();
    state.marks = {};
    state.listing = true;
    reinterpret_cast<BuildSaveList>(g_original_save_list)(window);
    state.listing = false;
    const int slot = newest_mark(state.marks);
    if (slot < 0 || !g_label_slot) return;
    auto* const entry = static_cast<std::uint8_t*>(window) + static_cast<std::size_t>(slot) * kSlotEntryStride;
    if (field<std::int32_t>(entry, kSlotEntryPresent) == 0) return;
    const char* const date = module_resources::string_text(entry + kSlotEntryDate);
    std::snprintf(g_game_text->text, sizeof(g_game_text->text), "%s - %s", g_autosave_label,
                  date != nullptr ? date : "");
    module_resources::assign_string(entry + kSlotEntryDate, g_game_text->text);
}

// ---- Loading a damaged save -----------------------------------------------------
//
// Bug: Loading_window::do_load (0x309db8) reads the whole file into a buffer and
// Game::load_state (0x30c1c8) parses it with no length checks: the
// rglIO_binary_stream readers (such as 0x1ff1b4) never compare the cursor with
// the length, and nothing calls eof(). The game's checksum is never written to
// the file, so a damaged body is parsed as garbage, past the end of the buffer,
// until a count check ends the game (rgl_error exits) or the game starts on a
// broken state. last_savegame_backup.sav, the previous version of the last
// saved slot, is never offered.
//
// Fix: before a load parses a sealed save or a slot archive, its seal or archive
// is checked. A damaged save that holds a complete sealed save followed by
// leftover bytes (see sealed_prefix) is cut to that save. Otherwise a damaged save
// is replaced by the backup when the backup is valid
// for the same slot and names the same player; the damaged file is kept next to
// it as "<slot>.damaged". Otherwise the game ends with a message naming the
// save, before parsing it, and no file is changed. Unsealed (older) saves load
// as before, but a load that read past the end of the file ends the game instead
// of starting it. (Leaving the loading window for a menu from inside its own
// check would run the rest of that check on the closed window's widgets, so the
// game ends as on its own load errors.)

void end_load(const char* reason) {
    std::snprintf(g_error_text, sizeof(g_error_text), "Savegame %s %s", file_name(g_loading_file.c_str()), reason);
    g_rgl_error("%s", g_error_text);
}

// The player's name in a save header: int magic, int version, int module
// version, then the save's and the player's names (int length, bytes).
constexpr std::size_t kHeaderBytes = 3 * sizeof(std::uint32_t) + 2 * (sizeof(std::uint32_t) + kMaxHeaderText);

bool header_player(const char* path, std::string* player) {
    std::uint8_t header[kHeaderBytes];
    const int fd = ::open(path, O_RDONLY | O_CLOEXEC);
    if (fd < 0) return false;
    struct stat info {};
    std::size_t size = 0;
    bool read = fstat(fd, &info) == 0;
    if (read && save_zip::is_archive(fd)) {
        save_zip::Member member;
        read = save_zip::read_member(fd, &member) &&
               save_zip::inflate_member(fd, member, static_cast<std::uint32_t>(kHeaderBytes),
                                        [&](const std::uint8_t* data, std::size_t count) {
                                            const std::size_t part = std::min(count, kHeaderBytes - size);
                                            std::memcpy(header + size, data, part);
                                            size += part;
                                            return true;
                                        });
    } else if (read) {
        size = static_cast<std::size_t>(std::min<off_t>(info.st_size, static_cast<off_t>(kHeaderBytes)));
        read = read_at(fd, header, size, 0);
    }
    ::close(fd);
    if (!read) return false;
    std::size_t at = 3 * sizeof(std::uint32_t);
    for (int field = 0; field < 2; ++field) {
        std::uint32_t length = 0;
        if (size - std::min(size, at) < sizeof(length)) return false;
        std::memcpy(&length, header + at, sizeof(length));
        at += sizeof(length);
        if (length > kMaxHeaderText || length > size - at) return false;
        if (field == 1) player->assign(reinterpret_cast<const char*>(header + at), length);
        at += length;
    }
    return true;
}

// Bug (Savedata export before Saves 1.0.2): writing over a longer file kept that
// file's tail, so a complete sealed save can be followed by leftover bytes that end
// in an older seal. The save is then the file up to its own seal: the first seal
// inside the file whose size is its own offset and whose CRC-32 matches. Returns
// the save's length with that seal; 0 when the file holds none.
off_t sealed_prefix(const char* path) {
    const int fd = ::open(path, O_RDONLY | O_CLOEXEC);
    if (fd < 0) return 0;
    struct stat info {};
    off_t found = 0;
    if (::fstat(fd, &info) == 0 && info.st_size > static_cast<off_t>(sizeof(Seal)) && info.st_size <= kMaxSaveBytes) {
        const off_t last = info.st_size - static_cast<off_t>(sizeof(Seal));  // the trailing seal, already damaged
        std::uint8_t chunk[kChunkBytes];
        // Chunks overlap by a magic's length less one, so no magic falls between two.
        for (off_t at = 0; found == 0 && at < last; at += static_cast<off_t>(sizeof(chunk) - sizeof(kSealMagic) + 1)) {
            const auto count = static_cast<std::size_t>(std::min<off_t>(sizeof(chunk), last - at + static_cast<off_t>(sizeof(kSealMagic)) - 1));
            if (!read_at(fd, chunk, count, at)) break;
            for (std::size_t i = 0; found == 0 && i + sizeof(kSealMagic) <= count; ++i) {
                if (chunk[i] != 'M' || std::memcmp(chunk + i, kSealMagic, sizeof(kSealMagic)) != 0) continue;
                const off_t offset = at + static_cast<off_t>(i);
                Seal seal{};
                std::uint32_t crc = 0;
                if (offset > 0 && offset < last && read_at(fd, &seal, sizeof(seal), offset) &&
                    seal.size == static_cast<std::uint32_t>(offset) && file_crc(fd, seal.size, &crc) && crc == seal.crc) {
                    found = offset + static_cast<off_t>(sizeof(Seal));
                }
            }
        }
    }
    ::close(fd);
    return found;
}

// The backup holds this slot's previous save: sealed or archived for the same
// slot, with the player of the damaged header when that header can still be read.
bool backup_of(const char* damaged, const char* slot, const char* backup) {
    std::string backup_slot;
    std::string backup_player;
    std::string damaged_player;
    return save_state(backup, &backup_slot) == SealState::kValid && backup_slot == slot &&
           header_player(backup, &backup_player) &&
           (!header_player(damaged, &damaged_player) || damaged_player == backup_player);
}

// A valid save loads (an archive through its checked stage); a damaged one is
// replaced by its backup first, or ends the load.
void check_save(const char* path) {
    discard_load_stage();
    if (is_archive(path)) {
        if (!g_archive_reader) end_load("is a ZIP save, and its reader is unavailable.");
        if (stage_load(path)) return;
        // An intact archive that could not be inflated: the app folder is full or unwritable.
        if (save_state(path, nullptr) == SealState::kValid) end_load("could not be unpacked: the device may be out of space.");
    } else if (save_state(path, nullptr) != SealState::kDamaged) {
        return;
    }
    const std::string damaged = std::string(path) + kDamagedSuffix;
    const off_t prefix = is_archive(path) ? 0 : sealed_prefix(path);
    if (prefix > 0 && copy_file(path, damaged.c_str()) && copy_file(path, path, prefix)) {
        modframework::log_built_in(g_owner, ANDROID_LOG_WARN, "%s had leftover bytes after its save: cut to its own seal "
                                   "(%lld bytes), original kept as %s%s", file_name(path), static_cast<long long>(prefix),
                                   file_name(path), kDamagedSuffix);
        return;
    }
    std::string backup(path, static_cast<std::size_t>(file_name(path) - path));
    backup += kBackupFile;
    // Each step leaves the slot whole: the damaged copy is synced before the
    // backup replaces the slot.
    if (backup_of(path, file_name(path), backup.c_str()) &&
        copy_file(path, damaged.c_str()) && copy_file(backup.c_str(), path) &&
        (!is_archive(path) || stage_load(path))) {
        modframework::log_built_in(g_owner, ANDROID_LOG_WARN, "%s was damaged: restored from %s, damaged copy kept as %s%s",
                                   file_name(path), kBackupFile, file_name(path), kDamagedSuffix);
        return;
    }
    end_load("is damaged and has no backup of it.");
}

int replacement_do_load(void* window, int* step, int* argument, void* status) {
    auto& state = modframework::thread_state<SaveThreadState>();
    g_loading.store(true, std::memory_order_release);
    if (*step == 0 && field<std::int32_t>(window, kLoadingMode) == kLoadSavedGame) {
        const char* const path = module_resources::string_text(static_cast<std::uint8_t*>(window) + kLoadingFile);
        g_loading_file = path != nullptr ? path : "";
        if (!g_loading_file.empty()) check_save(g_loading_file.c_str());
    }
    state.in_do_load = true;
    const int done = reinterpret_cast<LoadingDoLoad>(g_original_do_load)(window, step, argument, status);
    state.in_do_load = false;
    if (done == 1) {
        discard_load_stage();
        g_loading.store(false, std::memory_order_release);
    }
    return done;
}

void replacement_load_state(void* game, void* stream) {
    reinterpret_cast<LoadState>(g_original_load_state)(game, stream);
    if (field<std::int32_t>(stream, kStreamCursor) > field<std::int32_t>(stream, kStreamLength)) {
        end_load("is damaged: it ends before the game state does.");
    }
}

bool hook(std::uintptr_t offset, void* replacement, void** original) {
    return modframework::Runtime::instance().hook_built_in_function(g_owner, modframework::kGameLibrary, offset,
                                                                     replacement, original);
}

template <typename T>
T* game_data(std::uintptr_t offset, std::size_t size, bool writable = false) {
    return static_cast<T*>(modframework::Runtime::instance().resolve_built_in_game_data(
        g_owner, modframework::kGameLibrary, offset, size, writable));
}

// ---- Frame lock -----------------------------------------------------------------
//
// Each frame update (CMyD3DApplication::FrameMove 0x25861c, where the game's own
// saves run) holds g_frame_update ("Saving while the game runs a frame" above).
// A CHAIN link of this mod's own; Flaw Audit Fixes links the same function for
// its input lock, in either order.

int replacement_frame_move(void* application) {
    int& depth = modframework::thread_state<SaveThreadState>().frame_updates;
    if (depth++ == 0) g_frame_update.lock();  // nesting cannot lock itself out
    const int result = reinterpret_cast<FrameMove>(g_original_frame_move)(application);
    if (--depth == 0) g_frame_update.unlock();
    return result;
}

// ---- Module save folders --------------------------------------------------------
//
// Bug: the Android build names saves with a Windows separator,
// "%s%s\sg%d%d.sav" and "%s%s\last_savegame_backup.sav" (0x3ac9ac, 0x3ac859;
// the PC build uses '/'). On Android '\' is an ordinary character, so every save
// is a file literally named "Native\sg00.sav" beside the Savegames/Native folder
// the game creates for it (save_current_game 0x260014 makes it and writes
// new_game.sav inside). Copies to or from PC and file managers see wrong names.
//
// Fix: both formats use '/', so saves live in Savegames/<module>/ as on PC. The
// same two strings are used to save, list, load, delete and back up, so all of
// them move together. The launcher moves existing saves into the folders before
// the game starts, and back out when this mod is off (SavegameLayout in
// SavedataBackend.kt), so the game finds them either way.

bool apply_folder_patch(std::uintptr_t offset) {
    constexpr std::uint8_t kBackslash = '\\';
    constexpr std::uint8_t kSlash = '/';
    bool applied = false;
    return modframework::Runtime::instance().patch_built_in_bytes(g_owner, modframework::kGameLibrary, offset,
                                                                  &kBackslash, &kSlash, 1, &applied) &&
           applied;
}

// ---- Lifecycle ------------------------------------------------------------------

bool setting(const char* key, bool fallback) {
    return modframework::Runtime::instance().built_in_setting_bool(kId, key, fallback);
}

// The save list's hook and the fopen link read slot archives and autosave marks.
bool lists_wanted() {
    return setting(kArchiveSetting, false) || setting(kLabelSetting, true);
}

// Import hooks are registered before the game library loads.
bool prepare() {
    const char* game = modframework::kGameLibrary;
    if (bytehook_get_mode() != BYTEHOOK_MODE_MANUAL || !modframework::import_target_allowed(game, "libc.so")) {
        modframework::log_built_in(kId, ANDROID_LOG_WARN, "save file import hooks unavailable");
        return true;
    }
    const bool transaction = RemoveHook::install(game, "remove", "libc.so") && RenameHook::install(game, "rename", "libc.so");
    const bool lists = !lists_wanted() || FopenHook::install(game, "fopen", "libc.so");
    if (!transaction || !lists) modframework::log_built_in(kId, ANDROID_LOG_WARN, "save file import hooks unavailable");
    return true;
}

bool activate() {
    auto& runtime = modframework::Runtime::instance();
    const char* const game = modframework::kGameLibrary;
    g_game_base = runtime.game_memory_base();
    const bool slots_wanted = setting(kSlotsSetting, true);
    const bool label_wanted = setting(kLabelSetting, true);
    const bool archives_wanted = setting(kArchiveSetting, false);
    const std::int32_t minutes = std::clamp<std::int32_t>(
        runtime.built_in_setting_int(kId, kIntervalSetting, 2), 0, kMaxIntervalMinutes);

    const bool folders = apply_folder_patch(kSlotSeparatorOffset) && apply_folder_patch(kBackupSeparatorOffset);
    g_rgl_error = reinterpret_cast<RglError>(runtime.resolve_built_in_game_function(kId, game, kRglErrorOffset));
    const bool strings = module_resources::resolve(kId);
    const bool frame_lock = hook(kFrameMoveOffset, reinterpret_cast<void*>(&replacement_frame_move),
                                 &g_original_frame_move);
    const bool saving = frame_lock && hook(kSaveGameOffset, reinterpret_cast<void*>(&replacement_save_game),
                                           &g_original_save_game);
    const bool transaction = saving && save_transaction_ready();
    const bool loading =
        g_rgl_error != nullptr && strings &&
        hook(kLoadingDoLoadOffset, reinterpret_cast<void*>(&replacement_do_load), &g_original_do_load) &&
        hook(kLoadStateOffset, reinterpret_cast<void*>(&replacement_load_state), &g_original_load_state);

    // Game text (the skipped-autosave line, the label) in game memory.
    if (slots_wanted || label_wanted) {
        g_game_text = static_cast<GameText*>(runtime.allocate_built_in_game_memory(sizeof(GameText)));
        choose_texts(runtime.launcher_config_value(MF_LAUNCHER_CONFIG_GAME_LANGUAGE));
    }

    // Town autosaves are told apart inside the redirect: for their slot and their wait.
    g_cur_game = game_data<const std::uint8_t>(kCurGameOffset, sizeof(std::uint32_t));
    const bool redirect = (!slots_wanted && minutes == 0) ||
        (transaction && g_cur_game != nullptr &&
         hook(kRedirectOffset, reinterpret_cast<void*>(&replacement_redirect), &g_original_redirect));
    g_autosave_interval_ms = redirect ? static_cast<std::int64_t>(minutes) * 60 * 1000 : 0;

    // Autosave slots: the game's slot naming, its text line, and the callers told apart.
    bool slots = true;  // off
    if (slots_wanted) {
        g_android_application = game_data<const std::uint8_t>(kAndroidApplicationOffset, sizeof(std::uint32_t));
        g_slot_separator = game_data<const std::uint8_t>(kSlotSeparatorOffset, 1);
        g_window_manager = game_data<void>(kWindowManagerOffset, sizeof(std::uint32_t), true);
        g_post_message_line = reinterpret_cast<PostMessageLine>(
            runtime.resolve_built_in_game_function(kId, game, kPostMessageLineOffset));
        slots = transaction && redirect && strings && g_cur_game != nullptr && g_android_application != nullptr &&
                g_slot_separator != nullptr && g_window_manager != nullptr && g_post_message_line != nullptr &&
                g_game_text != nullptr &&
                hook(kEscapeCheckOffset, reinterpret_cast<void*>(&replacement_escape_check), &g_original_escape_check) &&
                hook(kDifficultyRatingOffset, reinterpret_cast<void*>(&replacement_difficulty_rating),
                     &g_original_difficulty_rating);
        g_autosave_slots = slots;
    }

    // The slot list: archive headers, and the autosave label.
    const bool lists = !lists_wanted() ||
        (strings && FopenHook::active() &&
         hook(kSaveListOffset, reinterpret_cast<void*>(&replacement_save_list), &g_original_save_list));
    g_label_slot = label_wanted && lists && g_game_text != nullptr;

    // Archives are read and written only with "zip-saves" on (SavegameLayout.readsArchives);
    // with it off the launcher converts slot archives to standard saves before the game starts.
    g_archive_reader = archives_wanted && loading && lists && FopenHook::active();
    g_archive_writes = g_archive_reader && transaction;

    const bool active = folders && frame_lock && saving && transaction && loading && redirect && slots && lists &&
                        (!label_wanted || g_label_slot) && (!archives_wanted || g_archive_writes);
    {
        modframework::log_built_in(kId, active ? ANDROID_LOG_INFO : ANDROID_LOG_ERROR,
                                   "module folders %s, frame lock %s, one save %s, safe transaction %s, load checks %s, "
                                   "autosave wait %s, autosave slots %s, slot label %s, zip saves %s",
                                   folders ? "on" : "unavailable", frame_lock ? "on" : "unavailable",
                                   saving ? "on" : "unavailable", transaction ? "on" : "unavailable",
                                   loading ? "on" : "unavailable", redirect ? "on" : "unavailable",
                                   !slots_wanted ? "off" : slots ? "on" : "unavailable",
                                   !label_wanted ? "off" : g_label_slot ? "on" : "unavailable",
                                   !archives_wanted ? "off" : g_archive_writes ? "on" : "unavailable");
    }
    return active;
}

// Packaged mods have started: the block writer and verifier link only where none of
// their hooks reach the save path (saves_writer.cpp).
bool after_packages() {
    if (save_transaction_ready()) link_writer(kId);
    return true;
}

}  // namespace

ScriptedAutosave::ScriptedAutosave() { ++modframework::thread_state<SaveThreadState>().scripted; }
ScriptedAutosave::~ScriptedAutosave() { --modframework::thread_state<SaveThreadState>().scripted; }

bool autosave_due() {
    const std::int64_t interval = g_autosave_interval_ms;
    const std::int64_t last = g_last_timed_autosave_ms.load(std::memory_order_relaxed);
    return interval <= 0 || last == 0 || real_time_ms() - last >= interval;
}

bool save_transaction_ready() {
    return g_original_save_game != nullptr && RemoveHook::active() && RenameHook::active();
}

bool save_in_progress() {
    return modframework::thread_state<SaveThreadState>().saving;
}

void fail_current_save() {
    auto& state = modframework::thread_state<SaveThreadState>();
    if (state.saving) state.write_failed = true;
}

bool current_save_failed() {
    const auto& state = modframework::thread_state<SaveThreadState>();
    return state.saving && state.write_failed;
}

bool register_with_framework() {
    modframework::BuiltInModSpec spec{kId, kVersion, prepare, activate};
    spec.after_packages = after_packages;
    return modframework::Runtime::instance().register_built_in(spec);
}

}  // namespace builtin::saves
