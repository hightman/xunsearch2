#include "snippets.hpp"
#include "scws_context.hpp"
#include "runtime.hpp"
#include <algorithm>
#include <functional>

namespace xs {
namespace {
struct Range {
    std::size_t begin, end;
};
// Same Han ranges used by xapian-scws2: other scripts retain native tokenisation.
bool han(unsigned c) {
    return c == 0x3007 || (c >= 0x3400 && c <= 0x4dbf) || (c >= 0x4e00 && c <= 0x9fff) ||
           (c >= 0xf900 && c <= 0xfaff) || (c >= 0x20000 && c <= 0x2fa1f) ||
           (c >= 0x30000 && c <= 0x3347f);
}
std::vector<std::size_t> offsets(const std::string &text) {
    std::vector<std::size_t> result;
    for (auto it = Xapian::Utf8Iterator(text); it != Xapian::Utf8Iterator(); ++it)
        result.push_back(it.raw() - text.data());
    result.push_back(text.size());
    return result;
}
std::string scoped_word(const std::string &term, const Field &field) {
    if (field.primary())
        return !term.empty() && term[0] == 'Q' ? term.substr(1) : "";
    std::string word;
    if (field.self() && term.compare(0, prefix(field.vno).size(), prefix(field.vno)) == 0)
        word = term.substr(prefix(field.vno).size());
    else if (field.mixed())
        word = term;
    if (word.empty() || static_cast<unsigned char>(word[0]) < 32 ||
        (word[0] >= 'A' && word[0] <= 'Z'))
        return "";
    return word;
}
void positive_terms(const Xapian::Query &query, std::set<std::string> &terms, unsigned depth,
                    unsigned &nodes) {
    if (!nodes || depth > 64)
        throw Error(413, "snippet_budget_exceeded", "Snippet query exceeds its node/depth budget");
    --nodes;
    if (query.get_type() == Xapian::Query::LEAF_TERM) {
        auto term = query.get_terms_begin();
        if (term != query.get_terms_end())
            terms.insert(*term);
        if (terms.size() > 4096)
            throw Error(413, "snippet_budget_exceeded",
                        "Snippets support at most 4096 query terms");
        return;
    }
    const auto count = query.get_num_subqueries();
    for (unsigned i = 0; i < count; ++i) {
        if (i && (query.get_type() == Xapian::Query::OP_AND_NOT ||
                  query.get_type() == Xapian::Query::OP_FILTER))
            break;
        positive_terms(query.get_subquery(i), terms, depth + 1, nodes);
    }
}
// Native snippets escape their source for HTML. Decode only this intermediate
// representation; no markup is returned to callers or interpreted from source.
std::pair<std::string, std::vector<Range>> decode_native(const std::string &marked) {
    constexpr std::string_view begin = "<XS2_SNIPPET_BEGIN>", end = "<XS2_SNIPPET_END>";
    std::string plain;
    std::vector<Range> ranges;
    std::optional<std::size_t> opening;
    for (std::size_t i = 0; i < marked.size();) {
        if (marked.compare(i, begin.size(), begin) == 0) {
            opening = plain.size();
            i += begin.size();
        } else if (marked.compare(i, end.size(), end) == 0) {
            if (opening && plain.size() > *opening)
                ranges.push_back({*opening, plain.size()});
            opening.reset();
            i += end.size();
        } else if (marked[i] == '&') {
            const auto semi = marked.find(';', i + 1);
            const auto entity =
                semi != marked.npos && semi - i <= 12 ? marked.substr(i + 1, semi - i - 1) : "";
            std::string decoded;
            if (entity == "amp")
                decoded = "&";
            else if (entity == "lt")
                decoded = "<";
            else if (entity == "gt")
                decoded = ">";
            else if (entity == "quot")
                decoded = "\"";
            else if (entity == "apos")
                decoded = "'";
            else if (!entity.empty() && entity[0] == '#') {
                std::size_t j = 1;
                const bool hex = j < entity.size() && (entity[j] == 'x' || entity[j] == 'X');
                if (hex)
                    ++j;
                unsigned code = 0;
                bool valid = j < entity.size();
                for (; j < entity.size() && valid; ++j) {
                    const unsigned char c = entity[j];
                    unsigned digit = c >= '0' && c <= '9'          ? c - '0'
                                     : hex && c >= 'a' && c <= 'f' ? c - 'a' + 10
                                     : hex && c >= 'A' && c <= 'F' ? c - 'A' + 10
                                                                   : 99;
                    valid = digit < (hex ? 16u : 10u) && code <= 0x10ffff / (hex ? 16u : 10u);
                    if (valid)
                        code = code * (hex ? 16u : 10u) + digit;
                }
                if (valid && code <= 0x10ffff && !(code >= 0xd800 && code <= 0xdfff))
                    Xapian::Unicode::append_utf8(decoded, code);
            }
            if (decoded.empty())
                plain += marked[i++];
            else {
                plain += decoded;
                i = semi + 1;
            }
        } else
            plain += marked[i++];
    }
    return {std::move(plain), std::move(ranges)};
}
} // namespace

Snippets::Snippets(const json &options, const FieldPlan &plan, const Xapian::Query &query,
                   Xapian::QueryParser &parser)
    : parser_(parser) {
    keys(options, {"fields", "length"});
    require(options.contains("fields") && options["fields"].is_array() &&
                !options["fields"].empty() && options["fields"].size() <= 8,
            "snippets.fields must contain 1..8 distinct string fields");
    if (options.contains("length")) {
        require(options["length"].is_number_integer() && options["length"] >= 1 &&
                    options["length"] <= 4096,
                "snippets.length must be 1..4096 codepoints");
        length_ = options["length"].get<std::size_t>();
    }
    std::set<std::string> terms, names;
    unsigned nodes = 8192;
    positive_terms(query, terms, 0, nodes);
    for (const auto &name : options["fields"]) {
        require(name.is_string(), "Snippet field names must be strings");
        const auto &field = plan.at(name.get<std::string>());
        require(!field.numeric(), "Snippets require a string or id field");
        require(names.insert(field.name).second, "Duplicate snippet field: " + field.name);
        FieldContext context{field, {}, {}, std::nullopt};
        for (const auto &term : terms) {
            auto word = scoped_word(term, field);
            if (word.empty())
                continue;
            context.words.insert(word);
            if (field.tokenizer.kind == TokenKind::Default && !han(*Xapian::Utf8Iterator(word))) {
                context.latin_words.insert(word);
                latin_words_.insert(word);
            }
        }
        fields_.push_back(std::move(context));
    }
}
const Xapian::MSet &Snippets::latin_model(FieldContext &field) {
    if (!model_) {
        // One bounded, single-document term model per request. This makes
        // native token boundaries available even for field-only index terms.
        model_ = std::make_unique<Xapian::WritableDatabase>("", Xapian::DB_BACKEND_INMEMORY);
        Xapian::Document words;
        for (const auto &word : latin_words_)
            words.add_term(word);
        model_->add_document(words);
        model_->commit();
    }
    if (!field.latin_matches) {
        Xapian::Enquire enquire(*model_);
        enquire.set_query(Xapian::Query(Xapian::Query::OP_OR, field.latin_words.begin(),
                                        field.latin_words.end()));
        field.latin_matches = enquire.get_mset(0, 1);
    }
    return *field.latin_matches;
}
json Snippets::generate(FieldContext &context, const std::string &text) {
    query_checkpoint();
    scanned_ += text.size();
    if (scanned_ > 4 * 1024 * 1024)
        throw Error(413, "snippet_budget_exceeded",
                    "Snippet source exceeds 4 MiB; reduce fields/limit");
    const auto chars = offsets(text);
    std::vector<Range> ranges;
    if (context.field.primary()) {
        if (context.words.count(text))
            ranges.push_back({0, text.size()});
    } else if (!context.words.empty() && context.field.tokenizer.kind != TokenKind::Default) {
        std::vector<TokenSpan> spans;
        const auto tokens = tokenize(context.field.tokenizer, text, &spans);
        for (std::size_t i = 0; i < tokens.size(); ++i) {
            const auto word =
                context.field.primary() ? tokens[i] : Xapian::Unicode::tolower(tokens[i]);
            if (context.words.count(word))
                ranges.push_back({spans[i].offset, spans[i].offset + spans[i].length});
        }
    } else if (!context.words.empty()) {
        for (std::size_t start = 0; start + 1 < chars.size();) {
            query_checkpoint();
            const bool chinese = han(*Xapian::Utf8Iterator(text.data() + chars[start]));
            std::size_t stop = start + 1;
            while (stop + 1 < chars.size() &&
                   han(*Xapian::Utf8Iterator(text.data() + chars[stop])) == chinese)
                ++stop;
            const auto part = text.substr(chars[start], chars[stop] - chars[start]);
            if (chinese && context.words.size() != context.latin_words.size()) {
                auto *scws = static_cast<scws2_t>(parser_.get_scws2());
                const auto result = scws2_segment(scws, part.data(), part.size(), SCWS2_SEARCH);
                if (!result)
                    throw Error(503, "snippet_failed", scws2_strerror(scws));
                struct Owner {
                    scws2_result_t value;
                    ~Owner() { scws2_result_free(value); }
                } owner{result};
                while (auto token = scws2_result_next(result))
                    if (context.words.count(
                            Xapian::Unicode::tolower(part.substr(token->offset, token->length))))
                        ranges.push_back({chars[start] + token->offset,
                                          chars[start] + token->offset + token->length});
            } else if (!chinese && !context.latin_words.empty()) {
                const auto marked =
                    latin_model(context).snippet(part, part.size() + 1, Xapian::Stem(), 0,
                                                 "<XS2_SNIPPET_BEGIN>", "<XS2_SNIPPET_END>", "");
                auto decoded = decode_native(marked);
                if (!decoded.second.empty()) {
                    const auto base = part.find(decoded.first);
                    if (base == part.npos)
                        throw Error(503, "snippet_failed",
                                    "Native snippet source cannot be located");
                    for (const auto &range : decoded.second)
                        ranges.push_back(
                            {chars[start] + base + range.begin, chars[start] + base + range.end});
                }
            }
            start = stop;
        }
    }
    std::sort(ranges.begin(), ranges.end(), [](const Range &a, const Range &b) {
        return a.begin < b.begin || (a.begin == b.begin && a.end < b.end);
    });
    std::vector<Range> merged;
    for (const auto &range : ranges) {
        if (!merged.empty() && range.begin < merged.back().end)
            merged.back().end = std::max(merged.back().end, range.end);
        else
            merged.push_back(range);
    }
    std::vector<Range> points;
    for (const auto &range : merged)
        points.push_back(
            {static_cast<std::size_t>(std::lower_bound(chars.begin(), chars.end(), range.begin) -
                                      chars.begin()),
             static_cast<std::size_t>(std::lower_bound(chars.begin(), chars.end(), range.end) -
                                      chars.begin())});
    const auto total = chars.size() - 1, width = std::min(length_, total);
    std::size_t begin = 0, best = 0, left = 0, right = 0;
    for (const auto &point : points) {
        auto candidate = point.begin > width / 3 ? point.begin - width / 3 : 0;
        candidate = std::min(candidate, total - width);
        while (left < points.size() && points[left].end <= candidate)
            ++left;
        while (right < points.size() && points[right].begin < candidate + width)
            ++right;
        if (right - left > best) {
            best = right - left;
            begin = candidate;
        }
    }
    const auto end = begin + width;
    json matches = json::array();
    bool truncated = false;
    for (std::size_t i = 0; i < points.size(); ++i) {
        const auto a = std::max(begin, points[i].begin), b = std::min(end, points[i].end);
        if (a >= b)
            continue;
        if (matches.size() >= 512) {
            truncated = true;
            break;
        }
        matches.push_back({{"offset", chars[a] - chars[begin]},
                           {"length", chars[b] - chars[a]},
                           {"char_offset", a - begin},
                           {"char_length", b - a}});
    }
    return {{"text", text.substr(chars[begin], chars[end] - chars[begin])},
            {"offset", chars[begin]},
            {"char_offset", begin},
            {"matches", matches},
            {"more_before", begin != 0},
            {"more_after", end != total},
            {"matches_truncated", truncated}};
}
json Snippets::for_hit(const json &stored) {
    json result = json::object();
    for (auto &context : fields_) {
        const auto value = stored.find(context.field.name);
        if (value != stored.end())
            result[context.field.name] = generate(context, value->get_ref<const std::string &>());
    }
    return result;
}
} // namespace xs
