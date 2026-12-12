#include "import_policy.hpp"
#include <chrono>
namespace xs {
std::int64_t wall_time_ms() {
    return std::chrono::duration_cast<std::chrono::milliseconds>(
               std::chrono::system_clock::now().time_since_epoch())
        .count();
}
std::string import_reason(const ImportPolicy &policy, const PendingImport &pending,
                          std::int64_t now) {
    if (!pending.operations)
        return {};
    if (pending.manual)
        return "manual";
    if (pending.control)
        return "control";
    if (pending.documents >= policy.documents)
        return "documents";
    if (pending.bytes >= policy.bytes)
        return "bytes";
    // A wall-clock correction must not postpone durable work indefinitely.
    if (now < pending.oldest_ms || now < pending.newest_ms)
        return "clock_adjustment";
    if (now - pending.oldest_ms >= policy.max_wait_ms)
        return "max_wait";
    if (now - pending.newest_ms >= policy.idle_ms)
        return "idle";
    return {};
}
} // namespace xs
