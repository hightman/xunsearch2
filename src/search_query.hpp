#pragma once
#include "fields.hpp"
#include <xapian.h>

namespace xs {
Xapian::Query build_search_query(const json &body, const FieldPlan &plan,
                                 const std::function<Xapian::Query(const std::string &)> &parse);
} // namespace xs
