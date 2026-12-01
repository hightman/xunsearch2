#pragma once
#include "fields.hpp"
#include <xapian.h>
namespace xs {
struct SearchOptions {
    struct SortField {
        Field field;
        bool descending;
    };
    std::string default_op = "and", sort_mode = "fields";
    bool diagnostics = false, match_info = false;
    std::vector<SortField> sorting;
    SearchOptions(const json &body, const FieldPlan &plan);
    Xapian::Query::op query_operator() const;
    std::unique_ptr<Xapian::MultiValueKeyMaker> sort_key() const;
};
json matching_info(const Xapian::Enquire &enquire, const Xapian::MSetIterator &hit,
                   const FieldPlan &plan);
json query_diagnostics(const Xapian::Query &query, const FieldPlan &plan,
                       const SearchOptions &options, const json &filters);
} // namespace xs
