#include "fields.hpp"
#include <iostream>
#include <set>
#include <stdexcept>

namespace {
void check(bool condition, const char *message) {
    if (!condition)
        throw std::runtime_error(message);
}
template <class Action> void rejected(Action action) {
    try {
        action();
    } catch (const xs::Error &error) {
        check(error.status == 400, "Unexpected rejection status");
        return;
    }
    throw std::runtime_error("Invalid field input was accepted");
}
} // namespace

int main() {
    try {
        check(xs::prefix(0) == "A" && xs::prefix(15) == "P", "Single digit prefix changed");
        check(xs::prefix(16) == "AB" && xs::prefix(17) == "BB" && xs::prefix(254) == "OP" &&
                  xs::prefix(255) == "PP",
              "Hexadecimal prefix order changed");
        std::set<std::string> prefixes;
        for (unsigned vno = 0; vno < 256; ++vno) {
            auto value = xs::prefix(vno);
            check(value.size() <= 2 &&
                      value.find_first_not_of("ABCDEFGHIJKLMNOP") == std::string::npos,
                  "Field prefix is not compact A-P encoding");
            check(prefixes.insert(value).second, "Field prefixes collide");
            check(value[0] != xs::key_term("id")[0] && value[0] != xs::presence_term(vno)[0],
                  "Field prefix collides with internal terms");
        }
        rejected([] { xs::prefix(256); });
        check(xs::key_term("AbC") == "QAbC" && xs::key_term("AbC") != xs::key_term("abc"),
              "Primary key namespace or case changed");

        xs::json input = xs::json::array({{{"name", "key"}, {"type", "id"}}});
        for (unsigned n = 1; n < 256; ++n)
            input.push_back({{"name", "field" + std::to_string(n)}});
        auto fields = xs::make_fields(input);
        check(fields.size() == 256 && fields.back()["vno"] == 255,
              "Boundary schema was rejected or misnumbered");
        auto schema = xs::json{{"format", 2}, {"fields", fields}};
        check(xs::field_plan(schema)->fields.size() == 256, "Boundary plan failed");
        schema["fields"].back()["vno"] = 256;
        rejected([&] { xs::field_plan(schema); });
        input.push_back({{"name", "overflow"}});
        rejected([&] { xs::make_fields(input); });
        check(xs::make_fields(xs::json::array({{{"name", "last"}}}), 255, false)[0]["vno"] == 255,
              "Last appended field was rejected");
        rejected([] { xs::make_fields(xs::json::array({{{"name", "overflow"}}}), 256, false); });
        std::cout << "Field encoding and capacity checks passed\n";
        return 0;
    } catch (const std::exception &error) {
        std::cerr << error.what() << '\n';
        return 1;
    }
}
