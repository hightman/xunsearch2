#include "fields.hpp"
#include <xapian.h>
#include <map>
#include <mutex>
#include <set>
namespace xs {
namespace {
constexpr unsigned max_fields = 256;
constexpr std::size_t max_tokens = 16384;
std::vector<std::size_t> boundaries(const std::string &text) {
    std::vector<std::size_t> result;
    for (std::size_t i = 0; i < text.size();) {
        result.push_back(i);
        const auto c = static_cast<unsigned char>(text[i]);
        unsigned count = c < 0x80                 ? 1
                         : c >= 0xc2 && c <= 0xdf ? 2
                         : c >= 0xe0 && c <= 0xef ? 3
                         : c >= 0xf0 && c <= 0xf4 ? 4
                                                  : 0;
        require(count && i + count <= text.size(), "Invalid UTF-8 string");
        for (unsigned j = 1; j < count; ++j)
            require((static_cast<unsigned char>(text[i + j]) & 0xc0) == 0x80,
                    "Invalid UTF-8 string");
        if (count >= 3) {
            const auto next = static_cast<unsigned char>(text[i + 1]);
            require(!(c == 0xe0 && next < 0xa0) && !(c == 0xed && next >= 0xa0) &&
                        !(c == 0xf0 && next < 0x90) && !(c == 0xf4 && next >= 0x90),
                    "Invalid UTF-8 string");
        }
        i += count;
    }
    result.push_back(text.size());
    return result;
}
unsigned parameter(const std::string &text) {
    require(!text.empty() && text.size() <= 5, "Tokenizer parameter must be 1..4096");
    unsigned result = 0;
    for (char c : text) {
        require(c >= '0' && c <= '9', "Tokenizer parameter must be a positive integer");
        result = result * 10 + c - '0';
    }
    require(result >= 1 && result <= 4096, "Tokenizer parameter must be 1..4096");
    return result;
}
} // namespace
void validate_value(const Field &field, const json &value) {
    if (value.is_null())
        return;
    if (field.numeric()) {
        require(value.is_number() && std::isfinite(value.get<double>()),
                "Expected finite numeric field: " + field.name);
    } else {
        require(value.is_string(), "Expected string field: " + field.name);
        const auto &text = value.get_ref<const std::string &>();
        require(text.size() <= 256 * 1024 && text.find('\0') == std::string::npos,
                "String exceeds 256 KiB or contains NUL: " + field.name);
        boundaries(text);
        if (field.primary())
            valid_id(text);
        else if ((field.self() || field.mixed()) && field.tokenizer.kind != TokenKind::Default)
            tokenize(field.tokenizer, text);
    }
}
void valid_field_name(const std::string &name) {
    valid_name(name);
    require(name.front() != '_', "Business field names must not begin with _");
}
void valid_id(const std::string &id) {
    require(!id.empty() && id.size() <= 180, "Document key must contain 1..180 UTF-8 bytes");
    for (unsigned char c : id)
        require(c >= 32 && c != 127, "Document key must not contain control characters");
    boundaries(id);
}
void valid_literal_term(const std::string &term) {
    require(!term.empty() && term.size() <= 180,
            "Literal index terms must contain 1..180 UTF-8 bytes");
    for (unsigned char c : term)
        require(c >= 32 && c != 127, "Literal terms must not contain control characters");
    boundaries(term);
    require(Xapian::Unicode::tolower(term).size() <= 180,
            "Normalized literal term exceeds 180 bytes");
}
std::string prefix(unsigned vno) {
    require(vno < max_fields, "Field limit reached (256)");
    // Uppercase A-P encode hexadecimal digits, least significant first.
    // Ordinary terms are lowercased before this prefix is attached.
    std::string result(1, static_cast<char>('A' + (vno & 15)));
    if (vno >= 16)
        result += static_cast<char>('A' + (vno >> 4));
    return result;
}
std::string key_term(const std::string &id) {
    return "Q" + id;
}
std::string presence_term(unsigned vno) {
    return std::string("\x02V") + std::to_string(vno);
}
Tokenizer parse_tokenizer(const std::string &definition) {
    require(!definition.empty() && definition.size() <= 1024,
            "Tokenizer must contain 1..1024 bytes");
    Tokenizer result;
    auto open = definition.find('(');
    auto name = definition.substr(0, open);
    const bool args = open != std::string::npos;
    std::string arg;
    if (args) {
        require(definition.back() == ')', "Tokenizer parameters must end with )");
        arg = definition.substr(open + 1, definition.size() - open - 2);
    }
    if (name == "default" || name == "full" || name == "none") {
        require(!args, "This tokenizer does not accept parameters");
        result.kind = name == "default" ? TokenKind::Default
                      : name == "full"  ? TokenKind::Full
                                        : TokenKind::None;
        result.canonical = name;
    } else if (name == "split") {
        result.kind = TokenKind::Split;
        result.separator = args ? arg : " ";
        require(!result.separator.empty() && result.separator.find('\0') == std::string::npos,
                "split requires a nonempty separator");
        boundaries(result.separator);
        result.canonical = "split(" + result.separator + ")";
    } else if (name == "xlen" || name == "xstep") {
        auto comma = arg.find(',');
        if (name == "xlen") {
            require(comma == std::string::npos, "xlen accepts one parameter");
            result.kind = TokenKind::Xlen;
            result.length = args ? parameter(arg) : 2;
            result.canonical = "xlen(" + std::to_string(result.length) + ")";
        } else {
            result.kind = TokenKind::Xstep;
            result.length = args ? parameter(arg.substr(0, comma)) : 2;
            result.start =
                comma == std::string::npos ? result.length : parameter(arg.substr(comma + 1));
            result.canonical =
                "xstep(" + std::to_string(result.length) + "," + std::to_string(result.start) + ")";
        }
    } else
        require(false, "Unknown tokenizer: " + name);
    return result;
}
std::vector<std::string> tokenize(const Tokenizer &tokenizer, const std::string &text,
                                  std::vector<TokenSpan> *spans) {
    std::vector<std::string> result;
    if (spans)
        spans->clear();
    auto add = [&](std::string term, std::size_t offset) {
        if (term.empty())
            return;
        valid_literal_term(term);
        require(result.size() < max_tokens, "Too many tokens in one field (16384)");
        if (spans)
            spans->push_back({offset, term.size()});
        result.push_back(std::move(term));
    };
    switch (tokenizer.kind) {
    case TokenKind::None:
        break;
    case TokenKind::Full:
        add(text, 0);
        break;
    case TokenKind::Split: {
        std::size_t begin = 0;
        while (true) {
            auto end = text.find(tokenizer.separator, begin);
            add(text.substr(begin, end == std::string::npos ? end : end - begin), begin);
            if (end == std::string::npos)
                break;
            begin = end + tokenizer.separator.size();
        }
        break;
    }
    case TokenKind::Xlen:
    case TokenKind::Xstep: {
        auto offsets = boundaries(text);
        const auto count = offsets.size() - 1;
        if (tokenizer.kind == TokenKind::Xlen) {
            for (std::size_t i = 0; i < count; i += tokenizer.length)
                add(text.substr(offsets[i],
                                offsets[std::min(count, i + tokenizer.length)] - offsets[i]),
                    offsets[i]);
        } else if (count) {
            for (std::size_t end = std::min<std::size_t>(count, tokenizer.start);;
                 end = std::min(count, end + tokenizer.length)) {
                add(text.substr(0, offsets[end]), 0);
                if (end == count)
                    break;
            }
        }
        break;
    }
    case TokenKind::Default:
        throw std::logic_error("Default tokenizer requires Xapian TermGenerator");
    }
    return result;
}
json normalize_field(const json &provided, unsigned vno) {
    object(provided);
    json input = provided;
    input.erase("vno");
    input.erase("prefix");
    keys(input,
         {"name", "type", "sortable", "index", "index_field", "tokenizer", "weight", "index_pos"});
    auto name = str(input, "name");
    valid_field_name(name);
    require(!input.contains("type") || input["type"].is_string(), "type must be a string");
    auto type = input.value("type", std::string("string"));
    require(type == "id" || type == "string" || type == "numeric" || type == "title" ||
                type == "body",
            "Unsupported field type: " + type);
    json result = {{"name", name}, {"type", type}, {"vno", vno}};
    if (type == "id") {
        keys(input, {"name", "type"});
        require(vno == 0, "The id field must be the first and only primary key field");
        result.update({{"sortable", false},
                       {"index", false},
                       {"index_field", true},
                       {"tokenizer", "full"},
                       {"weight", 0},
                       {"index_pos", false}});
        return result;
    }
    require(!input.contains("sortable") || input["sortable"].is_boolean(),
            "sortable must be boolean");
    result["sortable"] = input.value("sortable", type == "numeric");
    if (type == "numeric") {
        for (const auto *key : {"index", "index_field", "tokenizer", "weight", "index_pos"})
            require(!input.contains(key), std::string(key) + " is not applicable to numeric");
        return result;
    }
    for (const auto *key : {"index", "index_field", "index_pos"})
        require(!input.contains(key) || input[key].is_boolean(),
                std::string(key) + " must be boolean");
    require(!input.contains("tokenizer") || input["tokenizer"].is_string(),
            "tokenizer must be a string");
    auto tokenizer = parse_tokenizer(input.value("tokenizer", std::string("default")));
    require(!input.contains("weight") || (input["weight"].is_number_integer() &&
                                          input["weight"] >= 0 && input["weight"] <= 63),
            "weight must be 0..63");
    result["index"] = input.value("index", type == "title" || type == "body");
    result["index_field"] = input.value("index_field", type == "title");
    result["tokenizer"] = tokenizer.canonical;
    result["weight"] = input.value("weight", type == "title" ? 5 : 1);
    result["index_pos"] = input.value("index_pos", type == "title" || type == "body" ||
                                                       tokenizer.kind == TokenKind::Default);
    return result;
}
json public_schema(const json &schema) {
    json result = schema;
    result.erase("format");
    result["fields"] = json::array();
    for (const auto &field : schema.at("fields")) {
        const unsigned vno = field.at("vno");
        json compact = field;
        compact.erase("vno");
        if (field["type"] == "id") {
            compact = {{"name", field["name"]}, {"type", "id"}};
        } else {
            for (const auto *key :
                 {"index", "index_field", "tokenizer", "weight", "index_pos", "sortable"}) {
                if (!compact.contains(key))
                    continue;
                auto candidate = compact;
                candidate.erase(key);
                if (normalize_field(candidate, vno) == field)
                    compact = std::move(candidate);
            }
        }
        compact["vno"] = vno;
        if (field["type"] == "id")
            compact["prefix"] = "Q";
        else if (field.value("index_field", false))
            compact["prefix"] = prefix(vno);
        result["fields"].push_back(std::move(compact));
    }
    return result;
}
json make_fields(const json &fields, unsigned first_vno, bool project) {
    require(fields.is_array() && fields.size() + first_vno <= max_fields &&
                (!project || !fields.empty()),
            "A project needs an id field first and at most 256 fields");
    json result = json::array();
    std::map<std::string, bool> names;
    for (const auto &input : fields) {
        auto field = normalize_field(input, first_vno + result.size());
        require(names.emplace(field["name"].get<std::string>(), true).second,
                "Duplicate field name");
        result.push_back(std::move(field));
    }
    if (project)
        require(result[0]["type"] == "id", "The first field must have type=id");
    return result;
}
const Field &FieldPlan::at(const std::string &name) const {
    auto found = names.find(name);
    if (found == names.end())
        throw Error(400, "unknown_field", "Unknown field: " + name);
    return fields[found->second];
}
const Field *FieldPlan::term_field(std::string_view term) const {
    if (term.empty())
        return nullptr;
    if (term.front() == 'Q')
        return &fields.front();
    auto digit = [](char c) { return c >= 'A' && c <= 'P'; };
    if (!digit(term.front()))
        return nullptr;
    // Ordinary words are lowercased. A second uppercase digit belongs to the
    // prefix, so e.g. BB (slot 17) must never match B (slot 1).
    unsigned vno = term.front() - 'A';
    if (term.size() > 1 && digit(term[1])) {
        if (term[1] == 'A')
            return nullptr;
        vno += (term[1] - 'A') << 4;
    }
    return vno && vno < fields.size() && fields[vno].vno == vno ? &fields[vno] : nullptr;
}
std::shared_ptr<const FieldPlan> field_plan(const json &schema) {
    require(schema.value("format", 0) == 2, "Invalid project schema format");
    static std::mutex mutex;
    static std::map<std::string, std::shared_ptr<const FieldPlan>> cache;
    auto key = schema.dump();
    std::lock_guard<std::mutex> guard(mutex);
    auto found = cache.find(key);
    if (found != cache.end())
        return found->second;
    auto plan = std::make_shared<FieldPlan>();
    for (const auto &item : schema["fields"]) {
        Field f;
        f.name = item["name"];
        f.type = item["type"];
        f.vno = item["vno"];
        require(f.vno < max_fields, "Field limit reached (256)");
        f.sortable = item["sortable"];
        if (!f.numeric()) {
            f.index = item["index"];
            f.index_field = item["index_field"];
            f.weight = item["weight"];
            f.index_pos = item["index_pos"];
            f.tokenizer = parse_tokenizer(item["tokenizer"]);
        } else {
            f.index = false;
            f.index_field = false;
            f.weight = 0;
            f.index_pos = false;
        }
        plan->names.emplace(f.name, plan->fields.size());
        plan->fields.push_back(std::move(f));
    }
    std::set<std::string> mixed_rules;
    for (const auto &field : plan->fields)
        if (field.mixed())
            mixed_rules.insert(field.tokenizer.canonical);
    require(mixed_rules.size() <= 16,
            "At most 16 distinct tokenizer configurations may participate in mixed search");
    require(!plan->fields.empty() && plan->fields[0].primary() && plan->fields[0].vno == 0,
            "Invalid primary key schema");
    if (cache.size() >= 64)
        cache.erase(cache.begin());
    cache.emplace(std::move(key), plan);
    return plan;
}
json encode_fields(const json &values, const json &schema) {
    object(values);
    auto plan = field_plan(schema);
    json result = json::object();
    for (auto it = values.begin(); it != values.end(); ++it) {
        const auto &field = plan->at(it.key());
        validate_value(field, it.value());
        if (!it.value().is_null())
            result[std::to_string(field.vno)] = it.value();
    }
    return result;
}
json encode_document(const std::string &id, const json &values, const json &schema) {
    valid_id(id);
    object(values);
    auto plan = field_plan(schema);
    const auto &primary = plan->fields.front();
    if (values.contains(primary.name))
        require(values[primary.name].is_string() && values[primary.name] == id,
                "Document primary key must match the URL key");
    json fields = values;
    fields.erase("_index");
    fields[primary.name] = id;
    json extras = json::object();
    if (values.contains("_index")) {
        object(values["_index"]);
        for (auto it = values["_index"].begin(); it != values["_index"].end(); ++it) {
            const auto &f = plan->at(it.key());
            require(!f.primary() && !f.numeric() && (f.self() || f.mixed()),
                    "Supplemental indexing requires an indexed string field");
            keys(it.value(), {"terms", "texts"});
            require(!it.value().empty(), "Empty supplemental index entry");
            json entry = {{"terms", json::array()}, {"texts", json::array()}};
            if (it.value().contains("terms")) {
                const auto &terms = it.value()["terms"];
                require(terms.is_array() && terms.size() <= 1024,
                        "terms must contain at most 1024 entries");
                for (const auto &item : terms) {
                    std::string term;
                    unsigned weight = 1;
                    if (item.is_string())
                        term = item.get<std::string>();
                    else {
                        keys(item, {"term", "weight"});
                        term = str(item, "term");
                        require(!item.contains("weight") ||
                                    (item["weight"].is_number_integer() && item["weight"] >= 0 &&
                                     item["weight"] <= 63),
                                "Supplemental term weight must be 0..63");
                        weight = item.value("weight", 1);
                    }
                    valid_literal_term(term);
                    entry["terms"].push_back({{"term", term}, {"weight", weight}});
                }
            }
            if (it.value().contains("texts")) {
                const auto &texts = it.value()["texts"];
                require(texts.is_array() && texts.size() <= 64,
                        "texts must contain at most 64 strings");
                for (const auto &text : texts) {
                    validate_value(f, text);
                    require(text.is_string(), "Supplemental text must be a string");
                    entry["texts"].push_back(text);
                }
            }
            extras[std::to_string(f.vno)] = std::move(entry);
        }
    }
    return {{"id", id}, {"values", encode_fields(fields, schema)}, {"extra", extras}};
}
} // namespace xs
