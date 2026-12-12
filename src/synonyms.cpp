#include "synonyms.hpp"
#include <set>
namespace xs {
std::string synonym_term(const std::string &text) {
    valid_literal_term(text);
    auto lower = Xapian::Unicode::tolower(text);
    std::string result;
    bool space = false;
    for (char c : lower) {
        if (c == ' ') {
            space = !result.empty();
            continue;
        }
        if (space) {
            result += ' ';
            space = false;
        }
        result += c;
    }
    require(!result.empty(), "Synonym terms must not be blank");
    valid_literal_term(result);
    return result;
}
json synonym_table(const json &body) {
    object(body);
    require(body.size() <= 1000, "At most 1000 synonym sources per request");
    json result = json::object();
    std::size_t pairs = 0;
    for (auto entry = body.begin(); entry != body.end(); ++entry) {
        const auto key = synonym_term(entry.key());
        require(!result.contains(key), "Duplicate normalized synonym source");
        require(entry->is_array() && entry->size() <= 128,
                "Expected at most 128 targets per source");
        std::set<std::string> targets;
        for (const auto &value : *entry) {
            require(value.is_string(), "Synonym targets must be strings");
            // Preserve a self-only list until the action is applied. An empty
            // list explicitly removes every relation for a source on subtract.
            targets.insert(synonym_term(value.get<std::string>()));
        }
        pairs += targets.size() - targets.count(key);
        require(pairs <= 5000, "At most 5000 synonym relations per request");
        result[key] = targets;
    }
    return result;
}
void apply_synonyms(const std::vector<Xapian::WritableDatabase *> &databases, const json &operation,
                    const std::function<bool()> &current) {
    const auto action = str(operation, "action");
    std::size_t work = 0;
    auto check = [&] {
        if (++work % 64 == 0 && !current())
            throw std::runtime_error("Synonym owner or project was removed");
    };
    require(!databases.empty(), "Missing synonym database");
    if (action == "replace" || action == "clear") {
        for (auto *db : databases) {
            std::vector<std::string> keys;
            for (auto key = db->synonym_keys_begin(); key != db->synonym_keys_end(); ++key) {
                keys.push_back(*key);
                check();
            }
            for (const auto &key : keys) {
                db->clear_synonyms(key);
                check();
            }
        }
    } else if (action == "remove") {
        for (auto *db : databases) {
            if (operation.contains("target"))
                db->remove_synonym(str(operation, "source"), str(operation, "target"));
            else
                db->clear_synonyms(str(operation, "source"));
            check();
        }
    } else
        require(action == "add" || action == "set" || action == "subtract",
                "Unknown synonym operation");
    if (operation.contains("synonyms")) {
        for (auto entry = operation["synonyms"].begin(); entry != operation["synonyms"].end();
             ++entry) {
            if (action == "subtract") {
                for (auto *db : databases) {
                    if (entry->empty()) {
                        db->clear_synonyms(entry.key());
                        check();
                    } else
                        for (const auto &target : entry.value()) {
                            if (target == entry.key())
                                continue;
                            db->remove_synonym(entry.key(), target.get<std::string>());
                            check();
                        }
                }
                continue;
            }
            if (action == "set")
                for (auto *db : databases) {
                    db->clear_synonyms(entry.key());
                    check();
                }
            // The last component is db_a when present; no empty archive is created.
            for (const auto &target : entry.value()) {
                if (target == entry.key())
                    continue;
                databases.back()->add_synonym(entry.key(), target.get<std::string>());
                check();
            }
        }
    }
    if (!current())
        throw std::runtime_error("Synonym owner or project was removed");
}
json synonym_page(const Xapian::Database &database, const json &options) {
    if (options.contains("source")) {
        const auto key = str(options, "source");
        json targets = json::array();
        std::size_t bytes = 64 + json(key).dump().size();
        for (auto term = database.synonyms_begin(key); term != database.synonyms_end(key); ++term) {
            bytes += json(*term).dump().size() + 1;
            if (bytes > 4 * 1024 * 1024)
                throw Error(413, "result_too_large", "Synonym source exceeds 4 MiB");
            targets.push_back(*term);
        }
        if (targets.empty())
            throw Error(404, "synonym_not_found", "Synonym source was not found");
        return {{"source", key}, {"synonyms", targets}};
    }
    const auto after = options.value("after", std::string()),
               start = options.value("prefix", std::string());
    const auto limit = options.value("limit", 100);
    json result = {{"synonyms", json::object()}};
    std::string last;
    std::size_t bytes = 64;
    auto key = database.synonym_keys_begin(start), end = database.synonym_keys_end(start);
    if (!after.empty() && key != end)
        key.skip_to(after);
    for (; key != end; ++key) {
        if (!after.empty() && *key <= after)
            continue;
        if (result["synonyms"].size() >= static_cast<std::size_t>(limit)) {
            result["next"] = last;
            break;
        }
        json targets = json::array();
        bytes += json(*key).dump().size() + 16;
        for (auto term = database.synonyms_begin(*key); term != database.synonyms_end(*key);
             ++term) {
            bytes += json(*term).dump().size() + 1;
            if (bytes > 4 * 1024 * 1024)
                throw Error(413, "result_too_large", "Synonym page exceeds 4 MiB; reduce limit");
            targets.push_back(*term);
        }
        result["synonyms"][*key] = std::move(targets);
        last = *key;
        if (bytes > 4 * 1024 * 1024)
            throw Error(413, "result_too_large", "Synonym page exceeds 4 MiB; reduce limit");
    }
    return result;
}
std::string synonym_export(const Xapian::Database &database) {
    std::string result;
    for (auto key = database.synonym_keys_begin(); key != database.synonym_keys_end(); ++key)
        for (auto term = database.synonyms_begin(*key); term != database.synonyms_end(*key);
             ++term) {
            result += *key + "\t" + *term + "\n";
            if (result.size() > 4 * 1024 * 1024)
                throw Error(413, "result_too_large",
                            "Synonym export exceeds 4 MiB; use paginated listing");
        }
    return result;
}
SynonymOptions::SynonymOptions(const json &body) {
    if (body.contains("synonyms")) {
        require(body["synonyms"].is_boolean(), "synonyms must be boolean");
        enabled = body["synonyms"].get<bool>();
    }
    if (body.contains("synonym_weight")) {
        require(body["synonym_weight"].is_number(), "synonym_weight must be numeric");
        weight = body["synonym_weight"].get<double>();
        require(std::isfinite(weight) && weight >= 0 && weight <= 10,
                "synonym_weight must be between 0 and 10");
    }
}
void SynonymOptions::configure(Xapian::QueryParser &parser) const {
    parser.set_synonym_flags(Xapian::QueryParser::SYNONYM_GLOBAL |
                             Xapian::QueryParser::SYNONYM_MULTIWORD);
    parser.set_syn_scale(weight);
}
unsigned SynonymOptions::flags(unsigned base) const {
    return enabled ? base | Xapian::QueryParser::FLAG_AUTO_MULTIWORD_SYNONYMS |
                         Xapian::QueryParser::FLAG_SYNONYM
                   : base;
}
Xapian::Query token_query(const Tokenizer &tokenizer, const std::string &text,
                          const std::string &term_prefix, const Xapian::Database &database,
                          const SynonymOptions &options) {
    auto literal = [&](const std::string &value) {
        std::vector<Xapian::Query> terms;
        for (const auto &token : tokenize(tokenizer, value))
            terms.emplace_back(term_prefix + Xapian::Unicode::tolower(token));
        return Xapian::Query(Xapian::Query::OP_AND, terms.begin(), terms.end());
    };
    auto expand = [&](const std::string &source, const Xapian::Query &original) {
        if (!options.enabled)
            return original;
        std::vector<Xapian::Query> alternatives{original};
        for (auto target = database.synonyms_begin(source); target != database.synonyms_end(source);
             ++target) {
            auto candidate = literal(*target);
            if (!candidate.empty())
                alternatives.emplace_back(options.weight, candidate);
        }
        return alternatives.size() == 1
                   ? original
                   : Xapian::Query(Xapian::Query::OP_MAX, alternatives.begin(), alternatives.end());
    };
    std::vector<Xapian::Query> terms;
    const auto tokens = tokenize(tokenizer, text);
    for (const auto &token : tokens) {
        auto normalized = Xapian::Unicode::tolower(token);
        terms.push_back(expand(normalized, Xapian::Query(term_prefix + normalized)));
    }
    Xapian::Query result(Xapian::Query::OP_AND, terms.begin(), terms.end());
    std::string normalized;
    if (text.size() <= 180 && std::all_of(text.begin(), text.end(),
                                          [](unsigned char c) { return c >= 32 && c != 127; })) {
        auto value = Xapian::Unicode::tolower(text);
        bool space = false;
        for (char c : value) {
            if (c == ' ') {
                space = !normalized.empty();
                continue;
            }
            if (space) {
                normalized += ' ';
                space = false;
            }
            normalized += c;
        }
    }
    if (!normalized.empty() &&
        (tokens.size() != 1 || Xapian::Unicode::tolower(tokens.front()) != normalized))
        result = expand(normalized, result);
    return result;
}
} // namespace xs
