#include "log_calendar.hpp"
#include "core.hpp"
#include <ctime>
namespace xs {
namespace {
bool use_utc = false;
std::tm calendar_time(std::int64_t seconds) {
    const auto value = static_cast<time_t>(seconds);
    std::tm result{};
    if (!(use_utc ? gmtime_r(&value, &result) : localtime_r(&value, &result)))
        throw std::runtime_error("Invalid log date");
    return result;
}
std::int64_t parse_day(const std::string &day) {
    std::tm value{};
    char *end = strptime(day.c_str(), "%Y-%m-%d", &value);
    require(end && !*end && day.size() == 10, "Expected YYYY-MM-DD date");
    value.tm_isdst = -1;
    const auto seconds = use_utc ? timegm(&value) : mktime(&value);
    require(log_day(static_cast<std::int64_t>(seconds) * 1000) == day, "Invalid calendar date");
    return seconds;
}
} // namespace
void configure_log_timezone(const std::string &timezone) {
    require(timezone == "UTC" || timezone == "local", "Log timezone must be UTC or local");
    use_utc = timezone == "UTC";
}
std::string log_shift(const std::string &day, int days) {
    auto value = calendar_time(parse_day(day));
    value.tm_mday += days;
    value.tm_isdst = -1;
    const auto seconds = use_utc ? timegm(&value) : mktime(&value);
    return log_day(static_cast<std::int64_t>(seconds) * 1000);
}
std::string log_day(std::int64_t milliseconds) {
    auto value = calendar_time(milliseconds / 1000);
    char text[32];
    if (!strftime(text, sizeof text, "%Y-%m-%d", &value))
        throw std::runtime_error("Invalid date");
    return text;
}
std::string log_week(const std::string &day) {
    auto value = calendar_time(parse_day(day));
    char text[32];
    if (!strftime(text, sizeof text, "%G-W%V", &value))
        throw std::runtime_error("Invalid week");
    return text;
}
} // namespace xs
