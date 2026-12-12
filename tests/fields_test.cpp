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
        auto plan = xs::field_plan(schema);
        check(plan->fields.size() == 256, "Boundary plan failed");
        for (unsigned n = 1; n < 256; ++n)
            check(plan->term_field(xs::prefix(n) + "word") == &plan->fields[n],
                  "Term resolved to a different field");
        check(plan->term_field(xs::key_term("ABC")) == &plan->fields[0] &&
                  !plan->term_field("word") && !plan->term_field(xs::presence_term(17)),
              "Key, mixed or internal term resolved to the wrong field");
        schema["fields"].back()["vno"] = 256;
        rejected([&] { xs::field_plan(schema); });
        input.push_back({{"name", "overflow"}});
        rejected([&] { xs::make_fields(input); });
        check(xs::make_fields(xs::json::array({{{"name", "last"}}}), 255, false)[0]["vno"] == 255,
              "Last appended field was rejected");
        rejected([] { xs::make_fields(xs::json::array({{{"name", "overflow"}}}), 256, false); });
        auto declarations = xs::json::array({
            {{"name", "id"}, {"type", "id"}, {"vno", 88}, {"prefix", "not-used"}},
            {{"name", "title"}, {"type", "title"}},
            {{"name", "body"}, {"type", "body"}},
            {{"name", "tag"}, {"index_field", true}, {"tokenizer", "full"}, {"weight", 0}},
            {{"name", "price"}, {"type", "numeric"}},
            {{"name", "raw"}},
        });
        auto canonical = xs::make_fields(declarations);
        check(canonical[0]["vno"] == 0 && canonical[1]["index"] == true &&
                  canonical[1]["index_field"] == true && canonical[2]["index_field"] == false,
              "Index boolean defaults are incorrect");
        auto visible = xs::public_schema({{"format", 2}, {"fields", canonical}});
        check(visible["fields"][0] ==
                  xs::json({{"name", "id"}, {"type", "id"}, {"vno", 0}, {"prefix", "Q"}}),
              "Primary key presentation is not concise");
        check(visible["fields"][1]["prefix"] == "B" && !visible["fields"][1].contains("weight") &&
                  !visible["fields"][2].contains("prefix") &&
                  !visible["fields"][4].contains("prefix") &&
                  !visible["fields"][4].contains("sortable") &&
                  visible["fields"][3]["weight"] == 0 &&
                  !visible["fields"][3].contains("index_pos"),
              "Conditional field defaults were not omitted correctly");
        check(xs::make_fields(visible["fields"]) == canonical,
              "Visible fields do not round trip to the canonical schema");
        for (auto property :
             {"index", "index_field", "sortable", "weight", "index_pos", "tokenizer"}) {
            auto id = xs::json{{"name", "id"}, {"type", "id"}};
            id[property] = canonical[0][property];
            rejected([&] { xs::normalize_field(id, 0); });
        }
        for (auto property : {"index", "index_field", "weight", "index_pos", "tokenizer"}) {
            auto numeric = xs::json{{"name", "price"}, {"type", "numeric"}};
            numeric[property] = canonical[1][property];
            rejected([&] { xs::normalize_field(numeric, 1); });
        }
        rejected([] { xs::normalize_field({{"name", "bad"}, {"index", "both"}}, 1); });
        rejected([] { xs::normalize_field({{"name", "bad"}, {"index_field", 1}}, 1); });
        std::cout << "Field encoding, capacity and presentation checks passed\n";
        return 0;
    } catch (const std::exception &error) {
        std::cerr << error.what() << '\n';
        return 1;
    }
}
