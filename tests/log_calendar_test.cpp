#include "log_calendar.hpp"
#include <stdexcept>
#include <iostream>
#include <cstdlib>
#include <ctime>
namespace {
void check(bool condition) {
    if (!condition)
        throw std::runtime_error("Log calendar invariant failed");
}
} // namespace
int main() {
    try {
        xs::configure_log_timezone("UTC");
        check(xs::log_day(0) == "1970-01-01");
        check(xs::log_week("2021-01-01") == "2020-W53");
        check(xs::log_week("2021-01-04") == "2021-W01");
        check(xs::log_shift("2024-02-28", 1) == "2024-02-29");
        check(xs::log_shift("2024-03-01", -1) == "2024-02-29");
        check(xs::log_shift("2026-01-01", -30) == "2025-12-02");
        bool invalid = false;
        try {
            (void)xs::log_week("2025-02-29");
        } catch (const std::exception &) {
            invalid = true;
        }
        check(invalid);
        setenv("TZ", "America/New_York", 1);
        tzset();
        xs::configure_log_timezone("local");
        check(xs::log_day(1704067200000LL) == "2023-12-31");
        check(xs::log_shift("2026-03-08", 1) == "2026-03-09");
        check(xs::log_shift("2026-11-01", 1) == "2026-11-02");
        check(xs::log_shift("2026-03-09", -1) == "2026-03-08");
        xs::configure_log_timezone("UTC");
        check(xs::log_day(1704067200000LL) == "2024-01-01");
        std::cout << "Log calendar UTC/local, ISO week years, leap dates and DST: OK\n";
        return 0;
    } catch (const std::exception &e) {
        std::cerr << e.what() << '\n';
        return 1;
    }
}
