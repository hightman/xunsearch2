#pragma once
#include <cstdint>
#include <string>
namespace xs {
struct ImportPolicy {
    std::int64_t documents = 1000, bytes = 1024 * 1024, idle_ms = 1000, max_wait_ms = 5000;
};
struct PendingImport {
    std::int64_t operations = 0, documents = 0, bytes = 0, oldest_ms = 0, newest_ms = 0;
    bool control = false, manual = false;
};
std::int64_t wall_time_ms();
std::string import_reason(const ImportPolicy &policy, const PendingImport &pending,
                          std::int64_t now);
} // namespace xs
