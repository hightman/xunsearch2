#pragma once
#include "fields.hpp"
#include <xapian.h>
namespace xs {
std::string synonym_term(const std::string &text);
json synonym_table(const json &body);
void apply_synonyms(const std::vector<Xapian::WritableDatabase *> &databases, const json &operation,
                    const std::function<bool()> &current);
json synonym_page(const Xapian::Database &database, const json &options);
std::string synonym_export(const Xapian::Database &database);
struct SynonymOptions {
    bool enabled = true;
    double weight = 0.8;
    explicit SynonymOptions(const json &body);
    void configure(Xapian::QueryParser &parser) const;
    unsigned flags(unsigned base = Xapian::QueryParser::FLAG_DEFAULT) const;
};
Xapian::Query token_query(const Tokenizer &tokenizer, const std::string &text,
                          const std::string &term_prefix, const Xapian::Database &database,
                          const SynonymOptions &options);
} // namespace xs
