#include "facets.hpp"
#include "runtime.hpp"
#include <set>
namespace xs {
FacetCollector::FacetCollector(const json &options, const FieldPlan &plan) : plan_(plan) {
    keys(options, {"fields", "limit", "exact", "budget", "mode"});
    const auto mode = options.value("mode", std::string("value"));
    if (mode == "terms")
        mode_ = Mode::Terms;
    else if (mode == "auto")
        mode_ = Mode::Auto;
    else
        require(mode == "value", "facets.mode must be value, terms or auto");
    require(options.contains("fields") && options["fields"].is_array() &&
                !options["fields"].empty() && options["fields"].size() <= 8,
            "facets.fields must contain 1..8 unique field names");
    std::set<std::string> names;
    for (const auto &name : options["fields"]) {
        require(name.is_string(), "Facet field name must be a string");
        const auto &field = plan.at(name.get<std::string>());
        const bool terms = field.self() && !field.primary() && !field.numeric();
        require((mode_ != Mode::Terms && field.sortable) || (mode_ != Mode::Value && terms),
                "Field does not support requested facet mode: " + field.name);
        require(names.insert(field.name).second, "Duplicate facet field: " + field.name);
        counters_.push_back({field, terms ? prefix(field.vno) : "", {}, 0});
    }
    if (options.contains("exact")) {
        require(options["exact"].is_boolean(), "facets.exact must be boolean");
        exact_ = options["exact"].get<bool>();
    }
    auto integer = [&](const char *key, unsigned fallback, unsigned maximum) {
        if (!options.contains(key))
            return fallback;
        const auto &value = options[key];
        require(value.is_number_integer() && value >= 1 && value <= maximum,
                std::string("facets.") + key + " is out of range");
        return value.get<unsigned>();
    };
    limit_ = integer("limit", 10, 100);
    budget_ = integer("budget", 10000, 100000);
    require(!exact_ || !options.contains("budget"), "facets.budget cannot accompany exact=true");
}
void FacetCollector::count(Counter &counter, const std::string &raw) {
    auto found = counter.values.find(raw);
    if (found == counter.values.end()) {
        if (keys_ >= 10000 || raw.size() > 8 * 1024 * 1024 - bytes_)
            throw Error(413, "facets_too_large",
                        "Facet aggregation exceeds 10000 distinct values or 8 MiB; narrow the "
                        "query or reduce the budget/fields");
        ++keys_;
        bytes_ += raw.size();
        found = counter.values.emplace(raw, 0).first;
    }
    ++found->second;
}
void FacetCollector::operator()(const Xapian::Document &document, double) {
    query_checkpoint();
    if (!exact_ && checked_ >= budget_)
        return;
    ++checked_;
    for (auto &counter : counters_) {
        if (mode_ != Mode::Terms && counter.field.sortable) {
            const auto raw = document.get_value(counter.field.vno);
            if (!raw.empty()) {
                if (raw.front() != '\x01')
                    throw Error(503, "index_data_invalid", "Invalid facet value encoding");
                if (mode_ == Mode::Value || counter.field.numeric() || raw.size() > 1) {
                    count(counter, raw);
                    continue;
                }
            }
        }
        bool matched = false;
        const auto &key = counter.term_prefix;
        if (mode_ != Mode::Value && !key.empty()) {
            // A document's term list is unique regardless of WDF or position count.
            auto it = document.termlist_begin();
            it.skip_to(key);
            for (; it != document.termlist_end(); ++it) {
                query_checkpoint();
                const auto term = *it;
                if (term.compare(0, key.size(), key) != 0)
                    break;
                // A single digit prefix can also start a two-digit field.
                if (term.size() > key.size() && plan_.term_field(term) == &counter.field) {
                    count(counter, "\x01" + term.substr(key.size()));
                    matched = true;
                }
            }
        }
        if (!matched)
            ++counter.missing;
    }
}
Xapian::doccount FacetCollector::check_at_least(Xapian::doccount documents) const {
    return exact_ ? documents : std::min(documents, budget_);
}
json FacetCollector::result(const Xapian::MSet &matches) const {
    // The count seen by the spy cannot exceed the actual matching population.
    // Equality with its native upper bound therefore proves complete coverage.
    const bool complete = checked_ == matches.get_uncollapsed_matches_upper_bound();
    if (exact_ && !complete)
        throw Error(503, "facets_incomplete",
                    "Exact facet aggregation could not cover every match");
    json result = {{"checked", checked_}, {"exact", complete}, {"fields", json::object()}};
    if (!exact_)
        result["budget"] = budget_;
    std::size_t returned_bytes = 0;
    for (const auto &counter : counters_) {
        using Entry = std::pair<const std::string, Xapian::doccount>;
        std::vector<const Entry *> ordered;
        ordered.reserve(counter.values.size());
        for (const auto &entry : counter.values)
            ordered.push_back(&entry);
        std::sort(ordered.begin(), ordered.end(), [](auto a, auto b) {
            return a->second != b->second ? a->second > b->second : a->first < b->first;
        });
        json items = json::array();
        for (std::size_t i = 0; i < ordered.size() && i < limit_; ++i) {
            const auto value = ordered[i]->first.substr(1);
            json decoded =
                counter.field.numeric() ? json(Xapian::sortable_unserialise(value)) : json(value);
            json item = {{"value", decoded}, {"count", ordered[i]->second}};
            const auto item_bytes = item.dump().size();
            if (item_bytes > 4 * 1024 * 1024 - returned_bytes)
                throw Error(413, "result_too_large",
                            "Facet result exceeds 4 MiB; reduce facet limit or fields");
            returned_bytes += item_bytes;
            items.push_back(std::move(item));
        }
        result["fields"][counter.field.name] = {{"items", items},
                                                {"missing", counter.missing},
                                                {"distinct", counter.values.size()},
                                                {"truncated", ordered.size() > limit_}};
    }
    return result;
}
} // namespace xs
