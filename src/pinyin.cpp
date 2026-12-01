#include "pinyin.hpp"
#include "pinyin_data.hpp"
#include <xapian.h>
#include <unordered_map>
#include <unordered_set>
#include <string_view>
#include <functional>
#include <algorithm>
#include <cctype>
#include <set>
namespace xs {
namespace {
struct Dictionary {
    std::unordered_map<std::string_view, std::string_view> words;
    std::unordered_set<std::string> syllables;
    std::size_t longest = 1;
    Dictionary() {
        words.reserve(100000);
        std::string_view source(pinyin_data);
        for (std::size_t start = 0; start < source.size();) {
            auto end = source.find('\n', start);
            if (end == source.npos)
                end = source.size();
            auto line = source.substr(start, end - start);
            start = end + 1;
            auto gap = line.find(' ');
            if (gap == line.npos || gap == 0 || line.front() == '#')
                continue;
            const auto key = line.substr(0, gap), reading = line.substr(gap + 1);
            words.emplace(key, reading);
            longest = std::max(
                longest, static_cast<std::size_t>(std::distance(
                             Xapian::Utf8Iterator(std::string(key)), Xapian::Utf8Iterator())));
        }
        std::string_view values(syllable_data);
        for (std::size_t start = 0; start < values.size();) {
            auto end = values.find('\n', start);
            if (end == values.npos)
                end = values.size();
            auto word = values.substr(start, end - start);
            start = end + 1;
            while (!word.empty() && std::isspace(static_cast<unsigned char>(word.back())))
                word.remove_suffix(1);
            if (!word.empty() && word.front() != '#')
                syllables.emplace(word);
        }
        // The historical syllable table is incomplete. Single-character
        // readings supply the remaining explicit syllables (e.g. chong, nv).
        for (const auto &[key, readings] : words) {
            const std::string character(key);
            auto it = Xapian::Utf8Iterator(character);
            if (it == Xapian::Utf8Iterator() || ++it != Xapian::Utf8Iterator())
                continue;
            for (std::size_t start = 0; start < readings.size();) {
                auto end = readings.find(' ', start);
                if (end == readings.npos)
                    end = readings.size();
                auto reading = readings.substr(start, end - start);
                start = end + 1;
                if (reading.size() <= 6 && !reading.empty() &&
                    std::all_of(reading.begin(), reading.end(),
                                [](char c) { return c >= 'a' && c <= 'z'; }))
                    syllables.emplace(reading);
            }
        }
    }
};
const Dictionary &dictionary() {
    static const Dictionary result;
    return result;
}
bool han(unsigned value) {
    return (value >= 0x3400 && value <= 0x9fff) || (value >= 0xf900 && value <= 0xfaff) ||
           (value >= 0x20000 && value <= 0x323af);
}
char vowel(unsigned value) {
    switch (value) {
    case U'ā':
    case U'á':
    case U'ǎ':
    case U'à':
        return 'a';
    case U'ē':
    case U'é':
    case U'ě':
    case U'è':
        return 'e';
    case U'ī':
    case U'í':
    case U'ǐ':
    case U'ì':
        return 'i';
    case U'ō':
    case U'ó':
    case U'ǒ':
    case U'ò':
        return 'o';
    case U'ū':
    case U'ú':
    case U'ǔ':
    case U'ù':
        return 'u';
    case U'ü':
    case U'ǖ':
    case U'ǘ':
    case U'ǚ':
    case U'ǜ':
        return 'v';
    case U'ń':
    case U'ň':
    case U'ǹ':
        return 'n';
    case U'ḿ':
        return 'm';
    default:
        return 0;
    }
}
std::string normalize(const std::string &text) {
    std::string result;
    const auto lower = Xapian::Unicode::tolower(text);
    for (auto it = Xapian::Utf8Iterator(lower); it != Xapian::Utf8Iterator(); ++it) {
        const auto cp = *it;
        if (cp <= 32 || Xapian::Unicode::is_whitespace(cp))
            continue;
        if (auto latin = vowel(cp))
            result += latin;
        else if (cp == 0x0308 && !result.empty() && result.back() == 'u')
            result.back() = 'v';
        else if (cp == 0x0300 || cp == 0x0301 || cp == 0x0304 || cp == 0x030c)
            continue;
        else
            Xapian::Unicode::append_utf8(result, cp);
    }
    return result;
}
std::vector<std::string> split_syllables(const std::string &text, std::size_t wanted = 0) {
    if (text.empty() || text.size() > 180)
        return {};
    auto &dict = dictionary();
    const auto width = wanted ? wanted + 1 : 1;
    std::vector<int> memo((text.size() + 1) * width, -2);
    std::function<bool(std::size_t, std::size_t)> parse = [&](std::size_t offset,
                                                              std::size_t remaining) {
        if (offset == text.size())
            return !wanted || remaining == 0;
        if (wanted && !remaining)
            return false;
        auto &next = memo[offset * width + (wanted ? remaining : 0)];
        if (next != -2)
            return next >= 0;
        next = -1;
        for (std::size_t n = std::min<std::size_t>(6, text.size() - offset); n; --n) {
            if (!dict.syllables.count(text.substr(offset, n)))
                continue;
            if (parse(offset + n, wanted ? remaining - 1 : 0)) {
                next = static_cast<int>(n);
                return true;
            }
        }
        return false;
    };
    if (!parse(0, wanted))
        return {};
    std::vector<std::string> result;
    for (std::size_t offset = 0, remaining = wanted; offset < text.size();) {
        const auto size = static_cast<std::size_t>(memo[offset * width + (wanted ? remaining : 0)]);
        result.push_back(text.substr(offset, size));
        offset += size;
        if (wanted)
            --remaining;
    }
    return result;
}
std::vector<std::string> pronunciation(std::string_view value, std::size_t characters) {
    std::vector<std::string> pieces;
    std::string part;
    for (char c : value) {
        if (c == '\'') {
            if (!part.empty())
                pieces.push_back(part);
            part.clear();
        } else
            part += c;
    }
    if (!part.empty())
        pieces.push_back(part);
    if (pieces.size() > 1)
        return pieces;
    const auto text = pieces.empty() ? std::string() : pieces[0];
    auto parsed = split_syllables(text, characters);
    if (parsed.empty())
        parsed = split_syllables(text);
    return parsed.empty() ? std::vector<std::string>{text} : parsed;
}
std::string fold(std::string value) {
    if (value.size() >= 2 && (value[0] == 'z' || value[0] == 'c' || value[0] == 's') &&
        value[1] == 'h')
        value.erase(1, 1);
    if (!value.empty() && value[0] == 'n')
        value[0] = 'l';
    if (value.size() >= 2 && value[0] == 'b' &&
        (value[1] == 'a' || value[1] == 'o' || value[1] == 'i'))
        value[0] = 'p';
    for (const auto &ending : {std::string("ang"), std::string("eng"), std::string("ing")})
        if (value.size() >= ending.size() &&
            value.compare(value.size() - ending.size(), ending.size(), ending) == 0) {
            value.pop_back();
            break;
        }
    std::replace(value.begin(), value.end(), 'v', 'u');
    return value;
}
PhoneticForm form(const std::vector<std::string> &parts, bool chinese) {
    PhoneticForm result;
    result.chinese = chinese;
    for (const auto &part : parts) {
        if (part.empty())
            continue;
        result.full += part;
        result.initials += part.front();
        result.fuzzy += fold(part);
    }
    return result;
}
} // namespace
std::vector<PhoneticForm> phonetics(const std::string &text) {
    const auto normalized = normalize(text);
    if (normalized.size() > 512)
        return {};
    std::vector<unsigned> characters;
    std::vector<std::size_t> offsets{0};
    std::string copy;
    for (auto it = Xapian::Utf8Iterator(normalized); it != Xapian::Utf8Iterator(); ++it) {
        characters.push_back(*it);
        Xapian::Unicode::append_utf8(copy, *it);
        offsets.push_back(copy.size());
    }
    std::vector<PhoneticForm> result(1);
    const auto &dict = dictionary();
    for (std::size_t i = 0; i < characters.size();) {
        std::vector<PhoneticForm> alternatives;
        std::size_t consumed = 0;
        if (han(characters[i])) {
            for (auto n = std::min(dict.longest, characters.size() - i); n; --n) {
                if (!std::all_of(characters.begin() + i, characters.begin() + i + n, han))
                    continue;
                const auto key =
                    std::string_view(copy).substr(offsets[i], offsets[i + n] - offsets[i]);
                const auto found = dict.words.find(key);
                if (found == dict.words.end())
                    continue;
                auto readings = found->second;
                while (!readings.empty() && alternatives.size() < 4) {
                    while (!readings.empty() && readings.front() == ' ')
                        readings.remove_prefix(1);
                    auto end = readings.find_first_of(" \r\t");
                    if (end == readings.npos)
                        end = readings.size();
                    if (end)
                        alternatives.push_back(
                            form(pronunciation(readings.substr(0, end), n), true));
                    if (n > 1 || end == readings.size())
                        break;
                    readings.remove_prefix(end + 1);
                }
                consumed = n;
                break;
            }
        }
        if (alternatives.empty()) {
            consumed = 1;
            if (!han(characters[i]))
                while (i + consumed < characters.size() && !han(characters[i + consumed]))
                    ++consumed;
            const auto value = copy.substr(offsets[i], offsets[i + consumed] - offsets[i]);
            auto parts = split_syllables(value);
            PhoneticForm literal{value, value, value, han(characters[i])};
            if (!parts.empty())
                literal = form(parts, false);
            alternatives.push_back(std::move(literal));
        }
        std::vector<PhoneticForm> next;
        for (const auto &prefix : result) {
            for (const auto &suffix : alternatives) {
                if (next.size() >= 8)
                    break;
                next.push_back({prefix.full + suffix.full, prefix.initials + suffix.initials,
                                prefix.fuzzy + suffix.fuzzy, prefix.chinese || suffix.chinese});
            }
            if (next.size() >= 8)
                break;
        }
        result = std::move(next);
        i += consumed;
    }
    std::set<std::string> seen;
    result.erase(std::remove_if(result.begin(), result.end(),
                                [&](const auto &value) {
                                    return value.full.empty() || !seen.insert(value.full).second;
                                }),
                 result.end());
    return result;
}
std::string fuzzy_initials(std::string text) {
    for (char &c : text) {
        if (c == 'n')
            c = 'l';
        else if (c == 'b')
            c = 'p';
    }
    return text;
}
std::string auxiliary_recipe() {
    return phonetic_recipe;
}
} // namespace xs
