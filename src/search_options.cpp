#include "search_options.hpp"
#include <set>
#include <cmath>
namespace xs {
int SearchOptions::diagnostic_mode(const json &body) {
    if (!body.contains("diagnostics"))
        return 0;
    const auto &mode = body["diagnostics"];
    require(mode.is_number_integer() && mode >= 0 && mode <= 2,
            "diagnostics must be an integer in 0..2");
    return mode.get<int>();
}
namespace {
// Adapt the two numeric slots to native composite-key encoding. The temporary
// document is only a key buffer; no extra business field/value slot is allocated.
class GeographicKeyMaker : public Xapian::KeyMaker {
    std::vector<SearchOptions::SortField> sorting_;
    SearchOptions::GeographicSort geography_;
    Xapian::MultiValueKeyMaker encoder_;

  public:
    explicit GeographicKeyMaker(const SearchOptions &options)
        : sorting_(options.sorting), geography_(*options.geography) {
        Xapian::valueno slot = 0;
        for (const auto &item : sorting_) {
            if (!item.field)
                encoder_.add_value(slot++, false); // Invalid/missing points sort last.
            encoder_.add_value(slot++, item.descending);
        }
    }
    std::string operator()(const Xapian::Document &document) const override {
        Xapian::Document values;
        Xapian::valueno slot = 0;
        for (const auto &item : sorting_) {
            if (item.field)
                values.add_value(slot++, document.get_value(item.field->vno));
            else {
                auto distance = geography_.distance(document);
                values.add_value(slot++, distance ? "1" : "2");
                values.add_value(slot++, distance ? Xapian::sortable_serialise(*distance) : "");
            }
        }
        return encoder_(values);
    }
};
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
SearchOptions::GeographicSort::GeographicSort(const json &body, const FieldPlan &plan)
    : configuration(body) {
    keys(body, {"latitude", "longitude", "origin"});
    latitude = plan.at(str(body, "latitude"));
    longitude = plan.at(str(body, "longitude"));
    require(latitude.name != longitude.name, "Geographic sorting requires two distinct fields");
    require(latitude.numeric() && latitude.sortable && longitude.numeric() && longitude.sortable,
            "Geographic fields must be numeric with sortable=true");
    require(body.contains("origin"), "geo.origin is required");
    const auto &point = body["origin"];
    keys(point, {"latitude", "longitude"});
    auto coordinate = [&](const char *name, double minimum, double maximum) {
        require(point.contains(name) && point[name].is_number(),
                std::string("geo.origin.") + name + " must be numeric");
        const double value = point[name].get<double>();
        require(std::isfinite(value) && value >= minimum && value <= maximum,
                std::string("geo.origin.") + name + " is out of range");
        return value;
    };
    const double lat = coordinate("latitude", -90, 90), lon = coordinate("longitude", -180, 180);
    origin = Xapian::LatLongCoord(lat, lon);
}
std::optional<double>
SearchOptions::GeographicSort::distance(const Xapian::Document &document) const {
    auto coordinate = [&](const Field &field, double minimum,
                          double maximum) -> std::optional<double> {
        const auto encoded = document.get_value(field.vno);
        if (encoded.size() < 2 || encoded.front() != '\x01')
            return std::nullopt;
        const auto value = Xapian::sortable_unserialise(encoded.substr(1));
        if (!std::isfinite(value) || value < minimum || value > maximum)
            return std::nullopt;
        return value;
    };
    const auto lat = coordinate(latitude, -90, 90), lon = coordinate(longitude, -180, 180);
    if (!lat || !lon)
        return std::nullopt;
    const double metres = metric.pointwise_distance(origin, Xapian::LatLongCoord(*lat, *lon));
    if (!std::isfinite(metres) || metres < 0)
        return std::nullopt;
    return metres;
}
SearchOptions::SearchOptions(const json &body, const FieldPlan &plan) {
    if (body.contains("weighting"))
        weighting = str(body, "weighting");
    require(weighting == "bm25" || weighting == "bool" || weighting == "tfidf" ||
                weighting == "trad",
            "weighting must be bm25, bool, tfidf or trad");
    if (body.contains("cutoff")) {
        const auto &cutoff = body["cutoff"];
        keys(cutoff, {"percent", "weight"});
        if (cutoff.contains("percent")) {
            require(cutoff["percent"].is_number_integer() && cutoff["percent"] >= 0 &&
                        cutoff["percent"] <= 100,
                    "cutoff.percent must be 0..100");
            cutoff_percent = cutoff["percent"].get<int>();
        }
        if (cutoff.contains("weight")) {
            require(cutoff["weight"].is_number(), "cutoff.weight must be numeric");
            cutoff_weight = cutoff["weight"].get<double>();
            require(std::isfinite(cutoff_weight) && cutoff_weight >= 0 && cutoff_weight <= 1e12,
                    "cutoff.weight must be finite and in 0..1000000000000");
        }
    }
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
    diagnostics = diagnostic_mode(body) != 0;
    match_info = boolean("match_info");
    if (!body.contains("sort"))
        return;
    require(!cutoff_percent || sort_mode == "relevance",
            "Percentage cutoff with sort requires sort_mode=relevance; use weight cutoff for "
            "fields priority");
    json order = body["sort"].is_object() ? json::array({body["sort"]}) : body["sort"];
    require(order.is_array() && !order.empty() && order.size() <= 8,
            "sort must be an object or an array of 1..8 sort criteria");
    std::set<std::string> names;
    for (const auto &item : order) {
        keys(item, {"field", "geo", "order"});
        require(item.contains("field") != item.contains("geo"),
                "Sort criterion requires either field or geo");
        const auto direction = item.contains("order") ? str(item, "order") : "asc";
        require(direction == "asc" || direction == "desc", "sort.order must be asc or desc");
        if (item.contains("geo")) {
            require(!geography, "Only one geographic sort criterion is allowed");
            geography.emplace(item["geo"], plan);
            sorting.push_back({std::nullopt, direction == "desc"});
        } else {
            const auto &field = plan.at(str(item, "field"));
            require(field.sortable, "Sorting requires sortable=true: " + field.name);
            require(names.insert(field.name).second, "Duplicate sort field: " + field.name);
            sorting.push_back({field, direction == "desc"});
        }
    }
}
void SearchOptions::configure_scoring(Xapian::Enquire &enquire, bool cutoff) const {
    if (weighting == "bool")
        enquire.set_weighting_scheme(Xapian::BoolWeight());
    else if (weighting == "tfidf")
        enquire.set_weighting_scheme(Xapian::TfIdfWeight());
    else if (weighting == "trad")
        enquire.set_weighting_scheme(Xapian::BM25Weight(1, 0, 0, 1, 0));
    if (cutoff)
        enquire.set_cutoff(cutoff_percent, cutoff_weight);
}
Xapian::Query::op SearchOptions::query_operator() const {
    return default_op == "or" ? Xapian::Query::OP_OR : Xapian::Query::OP_AND;
}
std::unique_ptr<Xapian::KeyMaker> SearchOptions::sort_key() const {
    if (sorting.empty())
        return nullptr;
    if (geography)
        return std::make_unique<GeographicKeyMaker>(*this);
    auto key = std::make_unique<Xapian::MultiValueKeyMaker>();
    for (const auto &item : sorting)
        key->add_value(item.field->vno, item.descending);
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
