#include "document_index.hpp"
namespace xs {
std::string value_encoding(const Field &field, const json &value) {
    // A fixed presence byte makes the empty string distinct from an absent value.
    return std::string(1, '\x01') + (field.numeric()
                                         ? Xapian::sortable_serialise(value.get<double>())
                                         : value.get<std::string>());
}
namespace {
void index_text(Xapian::Document &doc, Xapian::TermGenerator &tg, const Field &field,
                const std::string &text, const std::string &term_prefix) {
    if (field.tokenizer.kind == TokenKind::Default) {
        if (field.index_pos)
            tg.index_text(text, field.weight, term_prefix);
        else
            tg.index_text_without_positions(text, field.weight, term_prefix);
    } else {
        for (const auto &token : tokenize(field.tokenizer, text)) {
            auto term = term_prefix + Xapian::Unicode::tolower(token);
            if (field.index_pos) {
                tg.increase_termpos(1);
                doc.add_posting(term, tg.get_termpos(), field.weight);
            } else
                doc.add_term(term, field.weight);
        }
    }
    tg.increase_termpos(100);
}
} // namespace
Xapian::docid index_document(Xapian::WritableDatabase &db, Xapian::TermGenerator &tg,
                             const json &schema, const json &payload, const std::string &database) {
    const auto plan = field_plan(schema);
    Xapian::Document doc;
    tg.set_document(doc);
    tg.set_termpos(0);
    json stored = json::object();
    auto route = [&](const Field &f, const std::string &text) {
        if (f.self())
            index_text(doc, tg, f, text, prefix(f.vno));
        if (f.mixed())
            index_text(doc, tg, f, text, "");
    };
    for (const auto &f : plan->fields) {
        auto key = std::to_string(f.vno);
        if (payload["values"].contains(key)) {
            const auto &value = payload["values"][key];
            if (f.primary())
                doc.add_boolean_term(key_term(value.get<std::string>()));
            else if (!f.numeric() && (f.self() || f.mixed()))
                route(f, value.get<std::string>());
            if (f.sortable) {
                doc.add_value(f.vno, value_encoding(f, value));
                doc.add_boolean_term(presence_term(f.vno));
            }
            stored[key] = value;
        }
        if (payload.contains("extra") && payload["extra"].contains(key)) {
            const auto &extra = payload["extra"][key];
            for (const auto &item : extra["terms"]) {
                const auto term = Xapian::Unicode::tolower(item["term"].get<std::string>());
                auto weight = f.weight * item["weight"].get<unsigned>();
                if (f.self())
                    doc.add_term(prefix(f.vno) + term, weight);
                if (f.mixed())
                    doc.add_term(term, weight);
            }
            for (const auto &text : extra["texts"])
                route(f, text.get<std::string>());
        }
    }
    const auto id = payload["id"].get<std::string>();
    doc.set_data(json({{"id", id}, {"database", database}, {"values", stored}}).dump());
    return db.replace_document(key_term(id), doc);
}
} // namespace xs
