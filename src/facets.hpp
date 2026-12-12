#pragma once
#include "fields.hpp"
#include <xapian.h>
#include <map>
namespace xs {
class FacetCollector final : public Xapian::MatchSpy {
    struct Counter {
        const Field &field;
        std::string term_prefix;
        std::map<std::string, Xapian::doccount> values;
        Xapian::doccount missing = 0;
    };
    enum class Mode { Value, Terms, Auto };
    Mode mode_ = Mode::Value;
    const FieldPlan &plan_;
    std::vector<Counter> counters_;
    void count(Counter &counter, const std::string &raw);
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
