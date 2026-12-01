#pragma once
#include "fields.hpp"
#include <xapian.h>
namespace xs {
std::string value_encoding(const Field &field, const json &value);
Xapian::docid index_document(Xapian::WritableDatabase &db, Xapian::TermGenerator &indexer,
                             const json &schema, const json &payload, const std::string &database);
} // namespace xs
