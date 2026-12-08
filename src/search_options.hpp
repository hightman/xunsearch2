#pragma once
#include "fields.hpp"
#include <xapian.h>
#include <optional>
namespace xs {
struct SearchOptions {
    struct GeographicSort {
        Field latitude, longitude;
        Xapian::LatLongCoord origin;
        Xapian::GreatCircleMetric metric;
        json configuration;
        GeographicSort(const json &body, const FieldPlan &plan);
        std::optional<double> distance(const Xapian::Document &document) const;
    };
    struct SortField {
        std::optional<Field> field;
        bool descending;
    };
    std::string default_op = "and", sort_mode = "fields";
    std::string weighting = "bm25";
    int cutoff_percent = 0;
    double cutoff_weight = 0;
    bool diagnostics = false, match_info = false;
    std::vector<SortField> sorting;
    std::optional<GeographicSort> geography;
    static int diagnostic_mode(const json &body);
    SearchOptions(const json &body, const FieldPlan &plan);
    Xapian::Query::op query_operator() const;
    std::unique_ptr<Xapian::KeyMaker> sort_key() const;
    void configure_scoring(Xapian::Enquire &enquire, bool cutoff = true) const;
};
json matching_info(const Xapian::Enquire &enquire, const Xapian::MSetIterator &hit,
                   const FieldPlan &plan);
json query_diagnostics(const Xapian::Query &query, const FieldPlan &plan,
                       const SearchOptions &options, const json &filters);
} // namespace xs
