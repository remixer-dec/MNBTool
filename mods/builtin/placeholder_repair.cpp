#include "placeholder_repair.h"

#include <algorithm>
#include <cstdint>

// Translations often carry variables typed outside ASCII: {С1} with a Cyrillic Es, {ｓ１}
// from a Japanese or Chinese IME (full-width braces, letters and digits), {s١} with
// Arabic-Indic digits, {рег4?…} transliterated. The engine only knows s<N>, reg<N> and
// playername (plus markers this leaves alone: {!}, {.suffix}, {a/b} choices), so it prints
// "UNRECOGNIZED TOKEN" where the name or number belonged.
//
// A variable is rewritten only when it is not valid as typed and one reading of it is: each
// character mapped to ASCII either by look (Cyrillic/Greek homoglyphs: р → p) or by sound
// (transliteration: р → r, С → s), with full-width forms and every script's decimal digits
// folded, letters lowercased and surrounding spaces trimmed. Full-width braces count as
// braces only around a whole variable; with ASCII braces only the name before '?' changes.
namespace builtin::language_support_fixes {
namespace {

// One code point from UTF-8 at `i` (advanced); malformed bytes read as themselves.
std::uint32_t next_code_point(const std::string& text, std::size_t* i) {
    const auto byte = [&](std::size_t at) { return static_cast<unsigned char>(text[at]); };
    const unsigned char lead = byte(*i);
    int length = lead < 0x80 ? 1 : (lead >> 5) == 0x6 ? 2 : (lead >> 4) == 0xE ? 3 : (lead >> 3) == 0x1E ? 4 : 1;
    if (*i + length > text.size()) length = 1;
    std::uint32_t code = length == 1 ? lead : lead & (0x7F >> length);
    for (int k = 1; k < length; ++k) {
        if ((byte(*i + k) & 0xC0) != 0x80) {
            length = 1;
            code = lead;
            break;
        }
        code = code << 6 | (byte(*i + k) & 0x3F);
    }
    *i += length;
    return code;
}

// Every decimal digit block in Unicode's basic plane that a translator's keyboard may type.
constexpr std::uint32_t kDigitZeros[] = {0x0660, 0x06F0, 0x07C0, 0x0966, 0x09E6, 0x0A66, 0x0AE6, 0x0B66,
                                         0x0BE6, 0x0C66, 0x0CE6, 0x0D66, 0x0DE6, 0x0E50, 0x0ED0, 0x0F20,
                                         0x1040, 0x1090, 0x17E0, 0x1810, 0x1946, 0x19D0, 0x1A80, 0x1A90,
                                         0x1B50, 0x1BB0, 0x1C40, 0x1C50, 0xA620, 0xA8D0, 0xA900, 0xA9D0,
                                         0xAA50, 0xABF0, 0xFF10};

int digit_value(std::uint32_t code) {
    if (code >= '0' && code <= '9') return static_cast<int>(code - '0');
    for (const std::uint32_t zero : kDigitZeros)
        if (code >= zero && code <= zero + 9) return static_cast<int>(code - zero);
    return -1;
}

struct Letter {
    std::uint32_t code;
    char look;   // the Latin letter it looks like, 0 for none
    char sound;  // its usual transliteration, 0 for none
};

// Cyrillic and Greek, lower and upper case.
constexpr Letter kLetters[] = {
    // Cyrillic
    {0x0430, 'a', 'a'}, {0x0410, 'a', 'a'}, {0x0431, 0, 'b'}, {0x0411, 0, 'b'}, {0x0432, 'b', 'v'},
    {0x0412, 'b', 'v'}, {0x0433, 'r', 'g'}, {0x0413, 'r', 'g'}, {0x0434, 0, 'd'}, {0x0414, 0, 'd'},
    {0x0435, 'e', 'e'}, {0x0415, 'e', 'e'}, {0x0451, 'e', 'e'}, {0x0401, 'e', 'e'}, {0x0437, '3', 'z'},
    {0x0417, '3', 'z'}, {0x0438, 'u', 'i'}, {0x0418, 'u', 'i'}, {0x0439, 'u', 'y'}, {0x0419, 'u', 'y'},
    {0x043A, 'k', 'k'}, {0x041A, 'k', 'k'}, {0x043B, 0, 'l'}, {0x041B, 0, 'l'}, {0x043C, 'm', 'm'},
    {0x041C, 'm', 'm'}, {0x043D, 'h', 'n'}, {0x041D, 'h', 'n'}, {0x043E, 'o', 'o'}, {0x041E, 'o', 'o'},
    {0x043F, 'n', 'p'}, {0x041F, 'n', 'p'}, {0x0440, 'p', 'r'}, {0x0420, 'p', 'r'}, {0x0441, 'c', 's'},
    {0x0421, 'c', 's'}, {0x0442, 't', 't'}, {0x0422, 't', 't'}, {0x0443, 'y', 'u'}, {0x0423, 'y', 'u'},
    {0x0444, 0, 'f'}, {0x0424, 0, 'f'}, {0x0445, 'x', 'h'}, {0x0425, 'x', 'h'}, {0x044B, 0, 'y'},
    {0x042B, 0, 'y'}, {0x044D, 0, 'e'}, {0x042D, 0, 'e'}, {0x0455, 's', 's'}, {0x0405, 's', 's'},
    {0x0456, 'i', 'i'}, {0x0406, 'i', 'i'}, {0x0458, 'j', 'j'}, {0x0408, 'j', 'j'}, {0x0501, 'd', 'd'},
    {0x04CF, 'l', 'l'}, {0x0491, 'r', 'g'}, {0x0490, 'r', 'g'}, {0x0454, 'e', 'e'}, {0x0404, 'e', 'e'},
    {0x0457, 'i', 'i'}, {0x0407, 'i', 'i'}, {0x04AF, 'y', 'u'}, {0x04AE, 'y', 'u'}, {0x04BB, 'h', 'h'},
    // Greek
    {0x03B1, 'a', 'a'}, {0x0391, 'a', 'a'}, {0x03B2, 'b', 'b'}, {0x0392, 'b', 'b'}, {0x03B3, 'y', 'g'},
    {0x0393, 'r', 'g'}, {0x03B4, 'd', 'd'}, {0x0394, 0, 'd'}, {0x03B5, 'e', 'e'}, {0x0395, 'e', 'e'},
    {0x03B6, 'z', 'z'}, {0x0396, 'z', 'z'}, {0x03B7, 'n', 'i'}, {0x0397, 'h', 'i'}, {0x03B9, 'i', 'i'},
    {0x0399, 'i', 'i'}, {0x03BA, 'k', 'k'}, {0x039A, 'k', 'k'}, {0x03BB, 0, 'l'}, {0x039B, 0, 'l'},
    {0x03BC, 'u', 'm'}, {0x039C, 'm', 'm'}, {0x03BD, 'v', 'n'}, {0x039D, 'n', 'n'}, {0x03BF, 'o', 'o'},
    {0x039F, 'o', 'o'}, {0x03C0, 'n', 'p'}, {0x03A0, 0, 'p'}, {0x03C1, 'p', 'r'}, {0x03A1, 'p', 'r'},
    {0x03C3, 'o', 's'}, {0x03C2, 'c', 's'}, {0x03A3, 0, 's'}, {0x03C4, 't', 't'}, {0x03A4, 't', 't'},
    {0x03C5, 'u', 'y'}, {0x03A5, 'y', 'y'}, {0x03C7, 'x', 'x'}, {0x03A7, 'x', 'x'},
};

bool is_space(std::uint32_t code) {
    return code == ' ' || code == '\t' || code == 0x00A0 || code == 0x3000;
}

// `name` read in one of the two ways, as lowercase ASCII; false when a character has no reading.
bool fold(const std::string& name, bool by_sound, std::string* out) {
    out->clear();
    std::size_t i = 0;
    while (i < name.size()) {
        std::uint32_t code = next_code_point(name, &i);
        if (code >= 0xFF01 && code <= 0xFF5E) code -= 0xFEE0;  // full-width ASCII
        const int digit = digit_value(code);
        if (digit >= 0) {
            out->push_back(static_cast<char>('0' + digit));
        } else if (code < 0x80) {
            const char c = static_cast<char>(code);
            out->push_back(c >= 'A' && c <= 'Z' ? static_cast<char>(c - 'A' + 'a') : c);
        } else {
            char mapped = 0;
            for (const Letter& letter : kLetters) {
                if (letter.code == code) {
                    mapped = by_sound ? letter.sound : letter.look;
                    break;
                }
            }
            if (mapped == 0) return false;
            out->push_back(mapped);
        }
    }
    return true;
}

bool all_digits(const std::string& text, std::size_t from) {
    if (from >= text.size()) return false;
    for (std::size_t i = from; i < text.size(); ++i)
        if (text[i] < '0' || text[i] > '9') return false;
    return true;
}

bool valid_name(const std::string& name) {
    return name == "playername" || (name.size() > 1 && name[0] == 's' && all_digits(name, 1)) ||
           (name.compare(0, 3, "reg") == 0 && all_digits(name, 3));
}

// The name between `begin` and `end` with spaces around it dropped.
std::string trimmed(const std::string& text, std::size_t begin, std::size_t end) {
    std::size_t i = begin;
    std::size_t first = end;
    std::size_t last = begin;
    while (i < end) {
        const std::size_t at = i;
        const std::uint32_t code = next_code_point(text, &i);
        if (!is_space(code)) {
            if (first == end) first = at;
            last = i;
        }
    }
    return first == end ? std::string() : text.substr(first, last - first);
}

// The engine's reading of a typed name (`raw`, `name` without its spaces), or empty when it
// already reads as typed (`ascii_braces`: inside { }) or no reading fits.
std::string reading(const std::string& raw, const std::string& name, bool ascii_braces) {
    if (name.empty() || (ascii_braces && valid_name(raw))) return {};
    if (valid_name(name)) return name;
    std::string folded;
    for (const bool by_sound : {false, true}) {
        if (fold(name, by_sound, &folded) && valid_name(folded)) return folded;
    }
    return {};
}

bool starts_with_at(const std::string& text, std::size_t at, const char* bytes, std::size_t length) {
    return text.compare(at, length, bytes, length) == 0;
}

constexpr const char* kWideOpen = "\xEF\xBD\x9B";   // U+FF5B
constexpr const char* kWideClose = "\xEF\xBD\x9D";  // U+FF5D
constexpr const char* kWideQuestion = "\xEF\xBC\x9F";  // U+FF1F

}  // namespace

std::size_t repair_placeholders(std::string* text) {
    std::string& value = *text;
    std::size_t repaired = 0;
    std::size_t i = 0;
    while (i < value.size()) {
        const bool ascii_open = value[i] == '{';
        const bool wide_open = !ascii_open && starts_with_at(value, i, kWideOpen, 3);
        if (!ascii_open && !wide_open) {
            ++i;
            continue;
        }
        const std::size_t content = i + (ascii_open ? 1 : 3);
        const std::size_t ascii_close = value.find('}', content);
        const std::size_t wide_close = value.find(kWideClose, content);
        const std::size_t close = std::min(ascii_close, wide_close);
        if (close == std::string::npos) break;
        const std::size_t close_length = close == ascii_close ? 1 : 3;
        // A condition {reg4?…:…}: only its name. Whole-variable forms otherwise.
        std::size_t name_end = value.find('?', content);
        if (name_end == std::string::npos || name_end > close) name_end = value.find(kWideQuestion, content);
        const bool condition = name_end != std::string::npos && name_end < close;
        if (!condition) name_end = close;
        const bool both_ascii = ascii_open && close == ascii_close;
        const std::string fixed =
            condition && !both_ascii ? std::string()
                                     : reading(value.substr(content, name_end - content), trimmed(value, content, name_end),
                                               both_ascii);
        if (fixed.empty()) {
            i = content;
            continue;
        }
        const std::string replacement =
            "{" + fixed + (condition ? value.substr(name_end, close - name_end) : std::string()) + "}";
        value.replace(i, close + close_length - i, replacement);
        i += replacement.size();
        ++repaired;
    }
    return repaired;
}

}  // namespace builtin::language_support_fixes
