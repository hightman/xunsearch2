#pragma once
#include "core.hpp"
#include <sys/types.h>
namespace xs {
constexpr std::size_t max_ipc_frame = 8 * 1024 * 1024;
fs::path coordinator_socket(const fs::path &root);
json coordinator_call(const fs::path &root, json message, int timeout_ms = 10000);
Reply forward_request(const Config &config, const Request &request);
void report_import(const fs::path &root, const std::string &project, const std::string &db,
                   const std::string &kind, std::int64_t id, std::int64_t epoch,
                   const std::string &identity, const std::string &writer_nonce,
                   const std::string &error = "",
                   const std::string &failure_type = "importer_error");
void mark_ready(int fd);
} // namespace xs
