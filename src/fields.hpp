#pragma once
#include "core.hpp"
#include <memory>
#include <string_view>
#include <unordered_map>
namespace xs {
enum class TokenKind { Default, Full, None, Split, Xlen, Xstep };
struct Tokenizer {
    TokenKind kind = TokenKind::Default;
    std::string separator;
    unsigned length = 2, start = 2;
    std::string canonical = "default";
};
Tokenizer parse_tokenizer(const std::string &definition);
struct TokenSpan {
    std::size_t offset, length;
};
std::vector<std::string> tokenize(const Tokenizer &tokenizer, const std::string &text,
                                  std::vector<TokenSpan> *spans = nullptr);
void valid_field_name(const std::string &name);
void valid_id(const std::string &id);
void valid_literal_term(const std::string &term);
std::string key_term(const std::string &id);
std::string presence_term(unsigned vno);
struct Field {
    std::string name, type;
    unsigned vno = 0, weight = 1;
    bool sortable = false, index_pos = true, index = false, index_field = false;
    Tokenizer tokenizer;
    bool self() const { return index_field; }
    bool mixed() const { return index; }
    bool numeric() const { return type == "numeric"; }
    bool primary() const { return type == "id"; }
};
void validate_value(const Field &field, const json &value);
struct FieldPlan {
    std::vector<Field> fields;
    std::unordered_map<std::string, std::size_t> names;
    const Field &at(const std::string &name) const;
    const Field *term_field(std::string_view term) const;
};
std::shared_ptr<const FieldPlan> field_plan(const json &schema);
json normalize_field(const json &input, unsigned vno);
json public_schema(const json &schema);
} // namespace xs
