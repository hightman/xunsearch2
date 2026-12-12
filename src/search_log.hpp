#pragma once
#include "storage.hpp"
#include "log_calendar.hpp"
#include "scws_context.hpp"
#include <xapian.h>
namespace xs {
bool log_maintenance_due(const json &layout, int days);
void apply_search_counts(Xapian::WritableDatabase &db, Xapian::TermGenerator &indexer,
                         const json &entries, int days, const std::function<bool()> &current);
void prune_search_counts(Xapian::WritableDatabase &db, int days,
                         const std::function<bool()> &current);
json accept_search_counts(const Config &config, const json &message);
json read_hot_rules(Store &store);
json replace_hot_rules(Store &store, const ProjectDirectory &directory, json body);
json read_hot_searches(const Config &config, const std::string &project, Store &store,
                       const json &body);
class SearchLogClient {
    struct Impl;
    std::unique_ptr<Impl> impl_;

  public:
    explicit SearchLogClient(const Config &config);
    ~SearchLogClient();
    bool record(const json &entry) noexcept;
    json statistics();
};
} // namespace xs
