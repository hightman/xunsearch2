#pragma once
#include <string>
#include <cstdint>
namespace xs {
// Configure once, before the process creates any worker threads.
void configure_log_timezone(const std::string &timezone);
std::string log_day(std::int64_t milliseconds);
std::string log_week(const std::string &day);
std::string log_shift(const std::string &day, int days);
} // namespace xs
