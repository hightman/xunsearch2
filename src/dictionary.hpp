#pragma once
#include "storage.hpp"
#include "scws_context.hpp"
namespace xs {
constexpr std::size_t dictionary_limit = 1024 * 1024;
std::string dictionary_file(const std::string &id);
std::string dictionary_path(const fs::path &directory, const std::string &id);
std::string freeze_dictionary(Store &store, const ProjectDirectory &directory, const fs::path &path,
                              const std::string &active);
void update_dictionary(Store &store, const ProjectDirectory &directory, const fs::path &path,
                       const std::string &text);
json dictionary_info(const ProjectDirectory &directory, const std::string &active, bool online);
json diagnose_tokens(const fs::path &directory, const std::string &id, const json &body);
} // namespace xs
