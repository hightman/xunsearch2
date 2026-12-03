#pragma once
#include "core.hpp"
#include <xapian.h>

namespace xs {
// Request-local bounded query tree; each string is parsed through the same field
// environment. Optional score-only branches are separate from the match set.
class SearchQuery {
    json root_, boosts_;
    unsigned nodes_ = 0;
    std::size_t bytes_ = 0;
    void validate(const json &node, unsigned depth, double scale);
    Xapian::Query build(const json &node,
                        const std::function<Xapian::Query(const std::string &)> &parse) const;

  public:
    explicit SearchQuery(const json &body);
    Xapian::Query build(const std::function<Xapian::Query(const std::string &)> &parse,
                        bool boosts = true) const;
    std::vector<std::string> logging_inputs() const;
    bool log_input() const {
        return !root_.is_string() || !root_.get_ref<const std::string &>().empty();
    }
};
} // namespace xs
