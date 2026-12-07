#pragma once
#include "storage.hpp"
namespace xs {
json processing_diagnostics(Store &store, const std::string &name);
void note_import_batch(Store &store, const std::string &project, const std::string &name,
                       std::int64_t sequence, double elapsed_ms);
void note_import_failure(Store &store, const std::string &name, const json &message);
json project_diagnostics(const Config &config, const std::string &project,
                         ProjectDirectory &directory, Store &store);
} // namespace xs
