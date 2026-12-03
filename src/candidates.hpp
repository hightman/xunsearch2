#pragma once
#include "storage.hpp"
#include <xapian.h>
#include <set>
namespace xs {
std::string candidate_key(const std::string &term);
struct CandidateChanges {
    bool enabled, full;
    std::set<std::string> terms;
    explicit CandidateChanges(bool enabled, bool recovery = false)
        : enabled(enabled), full(recovery) {}
    void capture(const Xapian::Document &document);
    void capture(const Xapian::Database &database, const std::string &key);
    void restore(const json &record, int generation, std::int64_t sequence);
    json data(int generation, std::int64_t sequence) const;
};
json candidate_state(Store &store);
void reset_candidate_source(Store &store);
void note_candidate_changes(Store &store, std::int64_t sequence, const json &changes);
bool candidates_due(Store &store, const std::string &project, const Config &config);
json schedule_candidates(const Config &config, const json &message);
void candidate_progress(Store &store, const json &message);
json candidate_status(Store &store, const Config &config);
void request_candidate_refresh(Store &store, const std::string &kind);
void write_candidate(Xapian::WritableDatabase &db, Xapian::TermGenerator &indexer,
                     const std::string &key, const json &data, const std::string &epoch = "");
// A chunk owns its native transaction, releases the shared source gate before committing,
// and reports progress only after commit. Normal log counts can run between chunks.
bool candidate_chunk(Store &store, const std::string &project, ProjectDirectory &directory,
                     Xapian::WritableDatabase &database, Xapian::TermGenerator &indexer,
                     const std::function<bool()> &current,
                     const std::function<json(const json &)> &report);
} // namespace xs
