#include "search_query.hpp"
#include "document_index.hpp"

namespace xs {
namespace {
using Query = Xapian::Query;

Query value_filter(const json &item, const Field &field) {
    require(field.sortable, "Value filtering requires sortable=true: " + field.name);
    auto encode = [&](const char *key) {
        const auto &value = item.at(key);
        require(!value.is_null(), "Filter value must not be null");
        validate_value(field, value);
        return value_encoding(field, value);
    };
    Query condition;
    if (item.contains("from") && item.contains("to"))
        condition = Query(Query::OP_VALUE_RANGE, field.vno, encode("from"), encode("to"));
    else if (item.contains("from"))
        condition = Query(Query::OP_VALUE_GE, field.vno, encode("from"));
    else if (item.contains("to"))
        condition = Query(Query::OP_VALUE_LE, field.vno, encode("to"));
    else {
        auto value = encode("value");
        condition = Query(Query::OP_VALUE_RANGE, field.vno, value, value);
    }
    return Query(Query::OP_AND, condition, Query(presence_term(field.vno)));
}

Query literal(const json &item, const FieldPlan &plan, bool maybe) {
    auto term = str(item, "term");
    const auto *field = item.contains("field") ? &plan.at(str(item, "field")) : nullptr;
    if (field) {
        require(field->self(), "Field term requires index_field=true: " + field->name);
        require(!maybe || field->weight > 0,
                "Cannot use maybe with term on field " + field->name + " because its weight is 0");
        if (field->primary()) {
            valid_id(term);
            return Query(key_term(term));
        }
    }
    valid_literal_term(term);
    return Query((field ? prefix(field->vno) : "") + Xapian::Unicode::tolower(term));
}
} // namespace

Xapian::Query build_search_query(const json &body, const FieldPlan &plan,
                                 const std::function<Query(const std::string &)> &parse) {
    static const json empty = json::array();
    const auto &extras = body.contains("extras") ? body.at("extras") : empty;
    require(extras.is_array() && extras.size() <= 32, "extras must contain at most 32 conditions");
    const auto text = body.contains("query") ? str(body, "query") : "";
    std::size_t bytes = 0;
    auto parsed = [&](const std::string &input) {
        require(!input.empty() && input.size() <= 4096, "Query must contain 1..4096 bytes");
        bytes += input.size();
        if (bytes > 16384)
            throw Error(413, "query_budget_exceeded", "Query strings exceed 16384 bytes in total");
        return parse(input);
    };
    // A parsed query can match nothing. Only an absent seed permits the first OR to seed it.
    bool seeded = !text.empty();
    Query result = seeded ? parsed(text) : Query(std::string_view());
    std::vector<Query> filters, optional;
    for (const auto &item : extras) {
        keys(item, {"op", "field", "term", "query", "weight", "value", "from", "to"});
        auto op = item.contains("op") ? str(item, "op") : "and";
        require(op == "and" || op == "or" || op == "filter" || op == "maybe",
                "Unknown extras operator: " + op);
        Query condition;
        if (item.contains("query"))
            condition = parsed(str(item, "query"));
        else if (op == "filter" &&
                 (item.contains("from") || item.contains("to") || item.contains("value")))
            condition = value_filter(item, plan.at(str(item, "field")));
        else
            condition = literal(item, plan, op == "maybe");

        if (op == "filter") {
            filters.push_back(condition);
            continue;
        }
        if (item.contains("weight")) {
            require(item["weight"].is_number(), "Query weight must be numeric");
            auto weight = item["weight"].get<double>();
            require(std::isfinite(weight) && weight >= 0 && weight <= 1000,
                    "Query weight must be finite and in 0..1000");
            condition = Query(weight, condition);
        }
        if (op == "maybe")
            optional.push_back(condition);
        else {
            result = seeded ? Query(op == "and" ? Query::OP_AND : Query::OP_OR, result, condition)
                            : condition;
            seeded = true;
        }
    }
    for (const auto &filter : filters)
        result = Query(Query::OP_FILTER, result, filter);
    for (const auto &bonus : optional)
        result = Query(Query::OP_AND_MAYBE, result, bonus);
    return result;
}
} // namespace xs
