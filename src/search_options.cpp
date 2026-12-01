#include "search_options.hpp"
#include <set>
namespace xs {
namespace {
json term_info(std::string term, const FieldPlan &plan) {
    if (term.empty() || static_cast<unsigned char>(term[0]) < 32)
        return nullptr;
    const bool stemmed = term[0] == 'Z';
    if (stemmed)
        term.erase(0, 1);
    if (term.empty())
        return nullptr;
    json result = json::object();
    if (term[0] == 'Q') {
        result["field"] = plan.fields.front().name;
        term.erase(0, 1);
    } else if (term[0] >= 'A' && term[0] <= 'P') {
        unsigned vno = term[0] - 'A';
        std::size_t length = 1;
        if (term.size() > 1 && term[1] >= 'A' && term[1] <= 'P') {
            vno += (term[1] - 'A') << 4;
            length = 2;
        }
        bool found = false;
        for (const auto &field : plan.fields)
            if (field.vno == vno && prefix(vno) == term.substr(0, length)) {
                result["field"] = field.name;
                found = true;
                break;
            }
        if (!found)
            return nullptr;
        term.erase(0, length);
    }
    result["term"] = term;
    if (stemmed)
        result["stemmed"] = true;
    return result;
}
const char *operator_name(Xapian::Query::op kind) {
    static const char *names[] = {
        "and",      "or",      "and_not",     "xor",          "and_maybe",    "filter",
        "near",     "phrase",  "value_range", "scale_weight", "elite_set",    "value_ge",
        "value_le", "synonym", "max",         "wildcard",     "edit_distance"};
    if (kind >= 0 && kind <= Xapian::Query::OP_EDIT_DISTANCE)
        return names[kind];
    if (kind == Xapian::Query::LEAF_MATCH_ALL)
        return "all";
    if (kind == Xapian::Query::LEAF_MATCH_NOTHING)
        return "none";
    if (kind == Xapian::Query::LEAF_TERM)
        return "term";
    return "other";
}
json expression(const Xapian::Query &query, const FieldPlan &plan, unsigned depth,
                unsigned &remaining, bool &truncated) {
    if (!remaining || depth > 64) {
        truncated = true;
        return {{"op", "truncated"}};
    }
    --remaining;
    json result = {{"op", operator_name(query.get_type())}};
    if (query.get_type() == Xapian::Query::LEAF_TERM) {
        auto term = query.get_terms_begin();
        if (term != query.get_terms_end()) {
            auto item = term_info(*term, plan);
            if (item.is_object())
                result.update(item);
            else
                result["op"] = "internal";
        }
        result["position"] = query.get_leaf_pos();
        result["wqf"] = query.get_leaf_wqf();
    } else if (query.get_num_subqueries()) {
        result["args"] = json::array();
        for (unsigned i = 0; i < query.get_num_subqueries(); ++i) {
            result["args"].push_back(
                expression(query.get_subquery(i), plan, depth + 1, remaining, truncated));
            if (!remaining) {
                if (i + 1 < query.get_num_subqueries())
                    truncated = true;
                break;
            }
        }
    }
    return result;
}
} // namespace
SearchOptions::SearchOptions(const json &body, const FieldPlan &plan) {
    if (body.contains("default_op"))
        default_op = str(body, "default_op");
    require(default_op == "and" || default_op == "or", "default_op must be and or or");
    if (body.contains("sort_mode"))
        sort_mode = str(body, "sort_mode");
    require(sort_mode == "fields" || sort_mode == "relevance",
            "sort_mode must be fields or relevance");
    require(!body.contains("sort_mode") || body.contains("sort"), "sort_mode requires sort");
    auto boolean = [&](const char *key) {
        if (!body.contains(key))
            return false;
        require(body[key].is_boolean(), std::string(key) + " must be boolean");
        return body[key].get<bool>();
    };
    diagnostics = boolean("diagnostics");
    match_info = boolean("match_info");
    if (!body.contains("sort"))
        return;
    json order = body["sort"].is_object() ? json::array({body["sort"]}) : body["sort"];
    require(order.is_array() && !order.empty() && order.size() <= 8,
            "sort must be an object or an array of 1..8 unique sortable fields");
    std::set<std::string> names;
    for (const auto &item : order) {
        keys(item, {"field", "order"});
        const auto &field = plan.at(str(item, "field"));
        require(field.sortable, "Sorting requires sortable=true: " + field.name);
        require(names.insert(field.name).second, "Duplicate sort field: " + field.name);
        const auto direction = item.contains("order") ? str(item, "order") : "asc";
        require(direction == "asc" || direction == "desc", "sort.order must be asc or desc");
        sorting.push_back({field, direction == "desc"});
    }
}
Xapian::Query::op SearchOptions::query_operator() const {
    return default_op == "or" ? Xapian::Query::OP_OR : Xapian::Query::OP_AND;
}
std::unique_ptr<Xapian::MultiValueKeyMaker> SearchOptions::sort_key() const {
    if (sorting.empty())
        return nullptr;
    auto key = std::make_unique<Xapian::MultiValueKeyMaker>();
    for (const auto &item : sorting)
        key->add_value(item.field.vno, item.descending);
    return key;
}
json matching_info(const Xapian::Enquire &enquire, const Xapian::MSetIterator &hit,
                   const FieldPlan &plan) {
    json result = {{"percent", hit.get_percent()}, {"terms", json::array()}, {"truncated", false}};
    for (auto term = enquire.get_matching_terms_begin(hit);
         term != enquire.get_matching_terms_end(hit); ++term) {
        auto item = term_info(*term, plan);
        if (item.is_null())
            continue;
        if (result["terms"].size() >= 256) {
            result["truncated"] = true;
            break;
        }
        result["terms"].push_back(std::move(item));
    }
    return result;
}
json query_diagnostics(const Xapian::Query &query, const FieldPlan &plan,
                       const SearchOptions &options, const json &filters) {
    bool truncated = false;
    unsigned remaining = 4096;
    auto tree = expression(query, plan, 0, remaining, truncated);
    json terms = json::array();
    std::set<std::string> seen;
    for (auto term = query.get_terms_begin(); term != query.get_terms_end(); ++term) {
        if (!seen.insert(*term).second)
            continue;
        auto item = term_info(*term, plan);
        if (item.is_null())
            continue;
        if (terms.size() >= 2048) {
            truncated = true;
            break;
        }
        terms.push_back(std::move(item));
    }
    return {{"default_op", options.default_op},
            {"expression", tree},
            {"terms", terms},
            {"filters", filters},
            {"truncated", truncated}};
}
} // namespace xs
