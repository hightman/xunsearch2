#include "pinyin.hpp"
#include "pinyin_data.hpp"
#include <xapian.h>
#include <string_view>
#include <functional>
#include <algorithm>
#include <cstdint>
#include <iterator>
#include <set>
namespace xs {
namespace {
#include "../third_party/pinyin/table.inc"
bool han(unsigned value) {
    return value == 0x3007 || (value >= 0x3400 && value <= 0x9fff) ||
           (value >= 0xf900 && value <= 0xfaff) || (value >= 0x20000 && value <= 0x3347f);
}
// The trie is embedded in the executable's read-only image. Integer offsets
// need no dynamic initialization or pointer fixups in each worker/importer.
std::pair<std::string_view, std::size_t> reading(const std::vector<unsigned> &text,
                                                 std::size_t start) {
    const PhoneticNode *node = &phonetic_nodes[0];
    std::pair<std::string_view, std::size_t> best;
    for (auto i = start; i < text.size() && han(text[i]); ++i) {
        const auto page = text[i] >> 8;
        if (i == start && page + 1 >= std::size(phonetic_root_pages))
            break;
        const auto *begin = phonetic_nodes + (i == start ? phonetic_root_pages[page] : node->first);
        const auto *end =
            i == start ? phonetic_nodes + phonetic_root_pages[page + 1] : begin + node->count;
        const auto *found =
            std::lower_bound(begin, end, text[i], [](const PhoneticNode &entry, unsigned cp) {
                return entry.codepoint < cp;
            });
        if (found == end || found->codepoint != text[i])
            break;
        node = found;
        if (node->reading)
            best = {phonetic_readings + node->reading, i - start + 1};
    }
    return best;
}
bool is_syllable(std::string_view value) {
    const auto *begin = std::begin(phonetic_syllables);
    const auto *end = std::end(phonetic_syllables);
    auto found = std::lower_bound(begin, end, value, [](const auto &entry, std::string_view word) {
        return std::string_view(entry) < word;
    });
    return found != end && std::string_view(*found) == value;
}
char vowel(unsigned value) {
    switch (value) {
    case U'ā':
    case U'á':
    case U'ǎ':
    case U'à':
        return 'a';
    case U'ê':
    case U'ế':
    case U'ề':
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
        else if (cp == 0x0300 || cp == 0x0301 || cp == 0x0302 || cp == 0x0304 || cp == 0x030c)
            continue;
        else
            Xapian::Unicode::append_utf8(result, cp);
    }
    return result;
}
std::vector<std::string> split_syllables(const std::string &text, std::size_t wanted = 0) {
    if (text.empty() || text.size() > 180)
        return {};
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
            if (!is_syllable(std::string_view(text).substr(offset, n)))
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
    if (characters == 1)
        return {std::string(value)};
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
    for (std::size_t i = 0; i < characters.size();) {
        std::vector<PhoneticForm> alternatives;
        std::size_t consumed = 0;
        if (han(characters[i])) {
            const auto match = reading(characters, i);
            auto readings = match.first;
            consumed = match.second;
            while (!readings.empty() && alternatives.size() < 4) {
                const auto end = readings.find(' ');
                alternatives.push_back(
                    form(pronunciation(readings.substr(0, end), consumed), true));
                if (end == readings.npos)
                    break;
                readings.remove_prefix(end + 1);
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
