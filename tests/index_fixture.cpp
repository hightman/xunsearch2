#include <xapian.h>
#include <nlohmann/json.hpp>
#include <iostream>

int main(int argc, char **argv) {
    try {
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
