#pragma once
#include "fields.hpp"
#include <xapian.h>
#include <map>
namespace xs {
class FacetCollector final : public Xapian::MatchSpy {
    struct Counter {
        Field field;
        std::map<std::string, Xapian::doccount> values;
        Xapian::doccount missing = 0;
    };
    std::vector<Counter> counters_;
    Xapian::doccount budget_ = 10000, checked_ = 0;
    unsigned limit_ = 10;
    bool exact_ = false;
    std::size_t keys_ = 0, bytes_ = 0;

  public:
    FacetCollector(const json &options, const FieldPlan &plan);
    void operator()(const Xapian::Document &document, double weight) override;
    Xapian::doccount check_at_least(Xapian::doccount documents) const;
    json result(const Xapian::MSet &matches) const;
};
} // namespace xs
