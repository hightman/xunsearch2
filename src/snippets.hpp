#pragma once
#include "fields.hpp"
#include <xapian.h>
#include <optional>
#include <set>

namespace xs {
class Snippets {
    struct FieldContext {
        Field field;
        std::set<std::string> words, latin_words;
        std::optional<Xapian::MSet> latin_matches;
    };
    std::unique_ptr<Xapian::WritableDatabase> model_;
    std::vector<FieldContext> fields_;
    std::set<std::string> latin_words_;
    Xapian::QueryParser &parser_;
    std::size_t length_ = 200, scanned_ = 0;
    const Xapian::MSet &latin_model(FieldContext &field);
    json generate(FieldContext &field, const std::string &text);

  public:
    Snippets(const json &options, const FieldPlan &plan, const Xapian::Query &query,
             Xapian::QueryParser &parser);
    json for_hit(const json &stored);
};
} // namespace xs
