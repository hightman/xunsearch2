#include "import_policy.hpp"
#include <iostream>
#include <stdexcept>
void expect(const xs::ImportPolicy &policy, const xs::PendingImport &pending, std::int64_t now,
            const std::string &reason) {
    if (xs::import_reason(policy, pending, now) != reason)
        throw std::runtime_error("Unexpected import eligibility: " + reason);
}
int main() {
    try {
        xs::ImportPolicy policy;
        xs::PendingImport pending;
        expect(policy, pending, 10000, "");
        pending = {1, 1, 100, 10000, 10000, false};
        expect(policy, pending, 10999, "");
        expect(policy, pending, 11000, "idle");
        pending.operations = 2;
        pending.documents = 1000;
        expect(policy, pending, 10000, "documents");
        pending.documents = 1;
        pending.bytes = policy.bytes;
        expect(policy, pending, 10000, "bytes");
        pending.bytes = 100;
        pending.newest_ms = 14999;
        expect(policy, pending, 14999, "");
        expect(policy, pending, 15000, "max_wait");
        expect(policy, pending, 9999, "clock_adjustment");
        pending.control = true;
        expect(policy, pending, 10000, "control");
        pending.control = false;
        pending.newest_ms = pending.oldest_ms = 10000;
        pending.manual = true;
        expect(policy, pending, 10000, "manual");
        pending.manual = false;
        policy.idle_ms = 0;
        expect(policy, pending, 10000, "idle");
        std::cout << "Import trigger boundaries passed\n";
        return 0;
    } catch (const std::exception &e) {
        std::cerr << e.what() << '\n';
        return 1;
    }
}
