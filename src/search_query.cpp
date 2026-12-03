#include "search_query.hpp"
#include <map>

namespace xs {
namespace {
Xapian::Query::op operation(const std::string &name) {
    static const std::map<std::string, Xapian::Query::op> names = {
        {"and", Xapian::Query::OP_AND},
        {"or", Xapian::Query::OP_OR},
        {"xor", Xapian::Query::OP_XOR},
        {"and_not", Xapian::Query::OP_AND_NOT},
        {"and_maybe", Xapian::Query::OP_AND_MAYBE},
        {"filter", Xapian::Query::OP_FILTER}};
    auto found = names.find(name);
    require(found != names.end(), "Unknown query operator: " + name);
    return found->second;
}
bool binary(Xapian::Query::op op) {
    return op == Xapian::Query::OP_AND_NOT || op == Xapian::Query::OP_AND_MAYBE ||
           op == Xapian::Query::OP_FILTER;
}
} // namespace
void SearchQuery::validate(const json &node, unsigned depth, double scale) {
    if (++nodes_ > 128 || depth > 16)
        throw Error(413, "query_budget_exceeded", "Query supports at most 128 nodes and 16 levels");
    if (node.is_string()) {
        const auto &text = node.get_ref<const std::string &>();
        require(text.size() <= 4096, "Each query string must be at most 4096 bytes");
        bytes_ += text.size();
        if (bytes_ > 16384)
            throw Error(413, "query_budget_exceeded", "Query strings exceed 16384 bytes in total");
        return;
    }
    keys(node, {"query", "op", "args", "weight"});
    if (node.contains("weight")) {
        require(node["weight"].is_number(), "Query weight must be numeric");
        const auto weight = node["weight"].get<double>();
        require(std::isfinite(weight) && weight >= 0 && weight <= 1000,
                "Query weight must be finite and in 0..1000");
        scale *= weight;
        require(std::isfinite(scale) && scale <= 1000000, "Nested query weight exceeds 1000000");
    }
    if (node.contains("query")) {
        require(!node.contains("op") && !node.contains("args") && node["query"].is_string(),
                "Query leaf requires a string query without op/args");
        validate(node["query"], depth, scale);
        return;
    }
    const auto name = str(node, "op");
    if (name == "all" || name == "none") {
        require(!node.contains("args"), "all/none query does not accept args");
        return;
    }
    auto op = operation(name);
    require(node.contains("args") && node["args"].is_array() && !node["args"].empty() &&
                node["args"].size() <= 32 && (!binary(op) || node["args"].size() == 2),
            "Query args must contain 1..32 children; and_not/and_maybe/filter require two");
    for (const auto &child : node["args"])
        validate(child, depth + 1, scale);
}
SearchQuery::SearchQuery(const json &body)
    : root_(body.value("query", json(""))), boosts_(body.value("boost", json::array())) {
    require(boosts_.is_array() && boosts_.size() <= 16, "boost must contain at most 16 queries");
    validate(root_, 1, 1);
    for (const auto &boost : boosts_)
        validate(boost, 1, 1);
}
Xapian::Query
SearchQuery::build(const json &node,
                   const std::function<Xapian::Query(const std::string &)> &parse) const {
    if (node.is_string()) {
        const auto &text = node.get_ref<const std::string &>();
        return text.empty() ? Xapian::Query(std::string_view()) : parse(text);
    }
    Xapian::Query result;
    if (node.contains("query"))
        result = build(node["query"], parse);
    else {
        const auto name = node["op"].get<std::string>();
        if (name == "all")
            result = Xapian::Query(std::string_view());
        else if (name != "none") {
            const auto op = operation(name);
            std::vector<Xapian::Query> children;
            for (const auto &child : node["args"])
                children.push_back(build(child, parse));
            result = binary(op) ? Xapian::Query(op, children[0], children[1])
                                : Xapian::Query(op, children.begin(), children.end());
        }
    }
    if (node.contains("weight"))
        result = Xapian::Query(node["weight"].get<double>(), result);
    return result;
}
Xapian::Query SearchQuery::build(const std::function<Xapian::Query(const std::string &)> &parse,
                                 bool boosts) const {
    auto result = build(root_, parse);
    if (boosts)
        for (const auto &boost : boosts_)
            result = Xapian::Query(Xapian::Query::OP_AND_MAYBE, result, build(boost, parse));
    return result;
}
std::vector<std::string> SearchQuery::logging_inputs() const {
    std::vector<std::string> result;
    std::function<void(const json &)> visit = [&](const json &node) {
        if (node.is_string()) {
            if (!node.get_ref<const std::string &>().empty())
                result.push_back(node.get<std::string>());
        } else if (node.contains("query"))
            visit(node["query"]);
        else if (node.contains("args")) {
            const auto op = operation(node["op"].get<std::string>());
            const auto count = binary(op) ? 1u : node["args"].size();
            for (std::size_t i = 0; i < count; ++i)
                visit(node["args"][i]);
        }
    };
    visit(root_);
    return result;
}
} // namespace xs
