#include "dictionary.hpp"
#include "runtime.hpp"
namespace xs {
std::string dictionary_file(const std::string &id) {
    require(
        id.size() == 32 &&
            std::all_of(id.begin(), id.end(),
                        [](char c) { return (c >= '0' && c <= '9') || (c >= 'a' && c <= 'f'); }),
        "Invalid dictionary snapshot identity");
    return ".dict-" + id + ".txt";
}
std::string dictionary_path(const fs::path &directory, const std::string &id) {
    return id.empty() ? "" : (directory / dictionary_file(id)).string();
}
namespace {
std::string text_for(const ProjectDirectory &directory, const std::string &id) {
    if (id.empty())
        return "";
    const auto text = directory.read_file(dictionary_file(id), dictionary_limit);
    if (!text)
        throw Error(503, "dictionary_unavailable", "Dictionary snapshot is unavailable");
    return *text;
}
std::string stage_dictionary(Store &store, const ProjectDirectory &directory, const fs::path &path,
                             const std::string &text) {
    require(text.size() <= dictionary_limit, "Dictionary exceeds 1 MiB");
    if (text.empty())
        return "";
    auto id = store.new_id();
    directory.write_file(dictionary_file(id), text);
    try {
        validate_dictionary(dictionary_path(path, id));
    } catch (const std::exception &e) {
        directory.remove_file(dictionary_file(id));
        throw Error(400, "invalid_dictionary", e.what());
    }
    if (!directory.current())
        throw Error(404, "project_not_found", "Project was removed or replaced");
    return id;
}
} // namespace
std::string freeze_dictionary(Store &store, const ProjectDirectory &directory, const fs::path &path,
                              const std::string &active) {
    const auto pending = directory.read_file("dict.txt", dictionary_limit);
    if (!pending || *pending == text_for(directory, active))
        return active;
    return stage_dictionary(store, directory, path, *pending);
}
void update_dictionary(Store &store, const ProjectDirectory &directory, const fs::path &path,
                       const std::string &text) {
    const auto id = stage_dictionary(store, directory, path, text);
    try {
        directory.write_file("dict.txt", text);
    } catch (...) {
        if (!id.empty() && directory.current())
            directory.remove_file(dictionary_file(id));
        throw;
    }
    if (!id.empty())
        directory.remove_file(dictionary_file(id));
}
json dictionary_info(const ProjectDirectory &directory, const std::string &active, bool online) {
    const auto active_text = text_for(directory, active);
    auto pending = directory.read_file("dict.txt", dictionary_limit);
    return {{"text", online ? active_text : pending.value_or(active_text)},
            {"active_version", active.empty() ? "builtin" : active},
            {"pending", pending && *pending != active_text},
            {"source_exists", pending.has_value()}};
}
json diagnose_tokens(const fs::path &directory, const std::string &id, const json &body) {
    keys(body, {"text", "mode"});
    const auto text = str(body, "text");
    require(text.size() <= 65536, "Diagnostic text exceeds 64 KiB");
    const auto mode = body.value("mode", std::string("search"));
    require(mode == "search" || mode == "standard", "mode must be search or standard");
    auto context = project_scws2(dictionary_path(directory, id));
    const auto result = scws2_segment(context.get(), text.data(), text.size(),
                                      mode == "search" ? SCWS2_SEARCH : SCWS2_STANDARD);
    if (!result)
        throw Error(400, "tokenize_failed", scws2_strerror(context.get()));
    struct ResultOwner {
        scws2_result_t value;
        ~ResultOwner() { scws2_result_free(value); }
    } owner{result};
    json tokens = json::array();
    std::size_t bytes = 0;
    while (auto *token = scws2_result_next(result)) {
        query_checkpoint();
        const auto value = text.substr(token->offset, token->length);
        json entry = {{"text", value},
                      {"term", Xapian::Unicode::tolower(value)},
                      {"offset", token->offset},
                      {"length", token->length},
                      {"char_offset", token->char_offset},
                      {"char_length", token->char_length},
                      {"pos", token->pos},
                      {"kind", token->kind == SCWS2_PRIMARY     ? "primary"
                               : token->kind == SCWS2_SECONDARY ? "secondary"
                                                                : "fallback"},
                      {"origin", token->origin == SCWS2_DICTIONARY ? "dictionary"
                                 : token->origin == SCWS2_BUILTIN  ? "builtin"
                                                                   : "unknown"}};
        bytes += entry.dump().size();
        if (bytes > 4 * 1024 * 1024)
            throw Error(413, "result_too_large", "Token diagnostic exceeds 4 MiB");
        tokens.push_back(std::move(entry));
    }
    return {{"tokens", std::move(tokens)},
            {"mode", mode},
            {"dictionary_version", id.empty() ? "builtin" : id}};
}
} // namespace xs
