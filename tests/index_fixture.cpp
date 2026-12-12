#include <xapian.h>
#include <nlohmann/json.hpp>
#include <iostream>

int main(int argc, char **argv) {
    try {
        if (argc == 3 && std::string(argv[1]) == "locked") {
            Xapian::Database db(argv[2]);
            std::cout << nlohmann::json{{"locked", db.locked()},
                                        {"checkpoint", db.get_metadata("xs.applied")}}
                             .dump()
                      << '\n';
            return 0;
        }
        if (argc == 4 && std::string(argv[1]) == "metadata") {
            const auto values = nlohmann::json::parse(argv[3]);
            Xapian::WritableDatabase db(argv[2], Xapian::DB_OPEN);
            for (auto value = values.begin(); value != values.end(); ++value)
                db.set_metadata(value.key(), value.value().get<std::string>());
            db.commit();
            return 0;
        }
        if (argc == 6 && std::string(argv[1]) == "create") {
            Xapian::WritableDatabase db(argv[2], Xapian::DB_CREATE);
            db.set_metadata("xs.index_id", argv[3]);
            db.set_metadata("xs.generation", argv[4]);
            db.set_metadata("xs.applied", argv[5]);
            db.commit();
            return 0;
        }
        if (argc == 4 && std::string(argv[1]) == "delete") {
            Xapian::WritableDatabase db(argv[2], Xapian::DB_OPEN);
            db.delete_document(std::string("Q") + argv[3]);
            db.commit();
            return 0;
        }
        if (argc == 4 && (std::string(argv[1]) == "write" || std::string(argv[1]) == "replace")) {
            auto synonyms = nlohmann::json::parse(argv[3]);
            Xapian::WritableDatabase db(argv[2], Xapian::DB_OPEN);
            if (std::string(argv[1]) == "replace") {
                std::vector<std::string> keys;
                for (auto key = db.synonym_keys_begin(); key != db.synonym_keys_end(); ++key)
                    keys.push_back(*key);
                for (const auto &key : keys)
                    db.clear_synonyms(key);
            }
            for (auto key = synonyms.begin(); key != synonyms.end(); ++key)
                for (const auto &term : key.value())
                    db.add_synonym(key.key(), term.get<std::string>());
            db.commit();
            return 0;
        }
        if (argc == 4 && std::string(argv[1]) == "log-seed") {
            const auto body = nlohmann::json::parse(argv[3]);
            Xapian::WritableDatabase db(argv[2], Xapian::DB_OPEN);
            for (const auto &entry : body.at("entries")) {
                auto bucket = entry.at("bucket").get<std::string>(),
                     text = entry.at("text").get<std::string>();
                const auto key = "Q" + bucket + ":" + text;
                Xapian::Document doc;
                doc.add_boolean_term(key);
                doc.add_boolean_term(bucket);
                doc.add_value(0, Xapian::sortable_serialise(entry.at("count").get<double>()));
                doc.add_value(1, text);
                doc.set_data(nlohmann::json{{"text", text}, {"count", entry.at("count")}}.dump());
                db.replace_document(key, doc);
            }
            if (body.contains("checkpoint"))
                db.set_metadata("xs.applied",
                                std::to_string(body["checkpoint"].get<std::int64_t>()));
            db.commit();
            return 0;
        }
        if (argc == 3 && std::string(argv[1]) == "candidate-stale") {
            Xapian::WritableDatabase db(argv[2], Xapian::DB_OPEN);
            std::vector<Xapian::docid> ids;
            for (auto id = db.postlist_begin("T"); id != db.postlist_end("T"); ++id)
                ids.push_back(*id);
            for (auto id : ids) {
                auto doc = db.get_document(id);
                auto data = nlohmann::json::parse(doc.get_data());
                data["derived_epoch"] = "different-pinyin-resource";
                data["spellings"].push_back("obsoletepinyin");
                doc.add_boolean_term("P=obsoletepinyin");
                db.add_spelling("obsoletepinyin", 1);
                doc.set_data(data.dump());
                db.replace_document(id, doc);
            }
            db.commit();
            return 0;
        }
        if (argc == 3 && std::string(argv[1]) == "spellings") {
            Xapian::Database db(argv[2]);
            nlohmann::json result = nlohmann::json::object();
            for (auto word = db.spellings_begin(); word != db.spellings_end(); ++word)
                result[*word] = word.get_termfreq();
            std::cout << result.dump();
            return 0;
        }
        if (argc == 3 && std::string(argv[1]) == "candidates") {
            Xapian::Database db(argv[2]);
            nlohmann::json result = nlohmann::json::object();
            for (auto id = db.postlist_begin("T"); id != db.postlist_end("T"); ++id) {
                const auto entry = nlohmann::json::parse(db.get_document(*id).get_data());
                result[entry.at("text").get<std::string>()] = entry;
            }
            std::cout << result.dump();
            return 0;
        }
        if (argc == 3 && std::string(argv[1]) == "read") {
            Xapian::Database db(argv[2]);
            nlohmann::json synonyms = nlohmann::json::object();
            for (auto key = db.synonym_keys_begin(); key != db.synonym_keys_end(); ++key) {
                auto terms = nlohmann::json::array();
                for (auto term = db.synonyms_begin(*key); term != db.synonyms_end(*key); ++term)
                    terms.push_back(*term);
                synonyms[*key] = std::move(terms);
            }
            std::cout << nlohmann::json({{"documents", db.get_doccount()}, {"synonyms", synonyms}})
                             .dump();
            return 0;
        }
        throw std::runtime_error("Invalid index fixture operation");
    } catch (const Xapian::Error &e) {
        std::cerr << e.get_description() << '\n';
    } catch (const std::exception &e) {
        std::cerr << e.what() << '\n';
    }
    return 1;
}
