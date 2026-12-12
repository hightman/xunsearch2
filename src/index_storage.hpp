#pragma once
#include "storage.hpp"
#include <xapian.h>
namespace xs {
struct IndexComponent {
    std::string id, canonical;
    int generation = 0;
};
// A reader must outlive every Xapian object derived from its database.
struct ReaderHandle;
class IndexReader {
    std::unique_ptr<ReaderHandle> handle_;

  public:
    IndexReader(const fs::path &directory, const IndexComponent &component);
    IndexReader(IndexReader &&) noexcept;
    ~IndexReader();
    Xapian::Database &database() const;
};
bool has_idle_index_readers();
void prune_index_readers();
json initial_layout(Store &store);
void save_layout(Store &store, const std::string &project, const std::string &name,
                 const json &layout);
std::vector<IndexComponent> online_components(const json &state);
fs::path retired_path(const std::string &id);
fs::path prepared_path(const std::string &id);
std::string index_identity(const fs::path &path);
fs::path locate_index(const fs::path &directory, const IndexComponent &component);
void sync_index_directory(const fs::path &directory);
void create_index(const fs::path &path, const std::string &id, int generation,
                  std::int64_t sequence);
void write_journal(const fs::path &path, const json &journal);
void clear_journal(const fs::path &path);
bool pending_write(const fs::path &directory, const json &state);
void replace_synonyms(Xapian::WritableDatabase &target, const std::vector<fs::path> &sources);
json rebuild_publication(Store &store, const json &state, const std::string &delta_id,
                         std::int64_t sequence);
json archive_publication(Store &store, const json &state);
json reset_publication(Store &store, const json &state, const std::string &delta_id,
                       const json &schema, const fs::path &directory);
void move_publication(const ProjectDirectory &directory, const fs::path &path, const json &plan,
                      const std::function<bool()> &current);
json finish_publication(Store &store, const std::string &project, const std::string &name,
                        const std::string &publication_id);
} // namespace xs
