#include "authorization.hpp"
#include <xapian.h>
#include <openssl/crypto.h>
#include <openssl/evp.h>
#include <openssl/rand.h>
#include <array>
#include <list>
#include <mutex>
#include <optional>
namespace xs {
namespace {
constexpr int iterations = 600000;
struct Credentials {
    std::string username, password;
};
std::optional<Credentials> credentials(const std::string &header) {
    if (header.size() < 7 || header.size() > 4096 ||
        Xapian::Unicode::tolower(header.substr(0, 6)) != "basic ")
        return std::nullopt;
    const auto first = header.find_first_not_of(' ', 6), last = header.find_last_not_of(' ');
    if (first == header.npos || last < first)
        return std::nullopt;
    const auto token = header.substr(first, last - first + 1);
    if (token.empty() || token.size() % 4)
        return std::nullopt;
    std::size_t padding = token.back() == '=' ? 1 : 0;
    if (padding && token.size() > 1 && token[token.size() - 2] == '=')
        ++padding;
    for (std::size_t i = 0; i < token.size() - padding; ++i) {
        const unsigned char c = token[i];
        if (!((c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || (c >= '0' && c <= '9') ||
              c == '+' || c == '/'))
            return std::nullopt;
    }
    std::string decoded(token.size() / 4 * 3, '\0');
    const int length = EVP_DecodeBlock(reinterpret_cast<unsigned char *>(decoded.data()),
                                       reinterpret_cast<const unsigned char *>(token.data()),
                                       static_cast<int>(token.size()));
    if (length < 0 || static_cast<std::size_t>(length) < padding)
        return std::nullopt;
    decoded.resize(length - padding);
    const auto colon = decoded.find(':');
    if (colon == decoded.npos || !colon)
        return std::nullopt;
    return Credentials{decoded.substr(0, colon), decoded.substr(colon + 1)};
}
std::string digest(const std::string &value) {
    std::array<unsigned char, 32> out;
    unsigned length = 0;
    if (EVP_Digest(value.data(), value.size(), out.data(), &length, EVP_sha256(), nullptr) != 1 ||
        length != out.size())
        throw Error(503, "authorization_unavailable", "Cannot compute authorization fingerprint");
    return std::string(reinterpret_cast<const char *>(out.data()), out.size());
}
bool same(const std::string &a, const std::string &b) {
    return a.size() == b.size() && CRYPTO_memcmp(a.data(), b.data(), a.size()) == 0;
}
bool administrator(const Config &config, const std::optional<Credentials> &value) {
    return !config.auth_user.empty() && value && value->username == config.auth_user &&
           same(digest(value->password), digest(config.auth_password));
}
[[noreturn]] void unauthorized() {
    throw Error(401, "unauthorized", "Basic credentials are required for this resource");
}
std::string hex(const std::string &bytes) {
    constexpr char alphabet[] = "0123456789abcdef";
    std::string out;
    for (unsigned char c : bytes) {
        out += alphabet[c >> 4];
        out += alphabet[c & 15];
    }
    return out;
}
std::string unhex(const json &value, std::size_t size) {
    if (!value.is_string() || value.get_ref<const std::string &>().size() != size * 2)
        throw Error(503, "authorization_invalid", "Invalid project authorization record");
    const auto &text = value.get_ref<const std::string &>();
    std::string result;
    auto digit = [](char c) -> unsigned {
        if (c >= '0' && c <= '9')
            return c - '0';
        if (c >= 'a' && c <= 'f')
            return c - 'a' + 10;
        throw Error(503, "authorization_invalid", "Invalid project authorization encoding");
    };
    for (std::size_t i = 0; i < text.size(); i += 2)
        result += static_cast<char>((digit(text[i]) << 4) | digit(text[i + 1]));
    return result;
}
std::string derive(const std::string &password, const std::string &salt, int count) {
    std::array<unsigned char, 32> out;
    if (PKCS5_PBKDF2_HMAC(password.data(), static_cast<int>(password.size()),
                          reinterpret_cast<const unsigned char *>(salt.data()),
                          static_cast<int>(salt.size()), count, EVP_sha256(), out.size(),
                          out.data()) != 1)
        throw Error(503, "authorization_unavailable", "Cannot derive project password");
    return std::string(reinterpret_cast<const char *>(out.data()), out.size());
}
json password_record(Store &store) {
    auto row = store.sql("SELECT value FROM metadata WHERE key='authorization'");
    if (!row.step())
        return nullptr;
    auto record = json::parse(row.text(0), nullptr, false);
    if (!record.is_object() || record.value("algorithm", json()) != "pbkdf2-sha256" ||
        !record.contains("iterations") || !record["iterations"].is_number_integer() ||
        record["iterations"] < 100000 || record["iterations"] > 2000000 ||
        !record.contains("salt") || !record.contains("hash"))
        throw Error(503, "authorization_invalid", "Invalid project authorization record");
    return record;
}
bool verify(const json &record, const std::string &password) {
    if (password.empty() || password.size() > 256)
        return false;
    const auto salt = unhex(record.at("salt"), 16), expected = unhex(record.at("hash"), 32);
    auto material = record.dump();
    material.push_back('\0');
    material += password;
    const auto key = digest(material);
    static std::mutex mutex;
    static std::list<std::string> accepted;
    {
        std::lock_guard<std::mutex> guard(mutex);
        auto found = std::find(accepted.begin(), accepted.end(), key);
        if (found != accepted.end()) {
            accepted.splice(accepted.begin(), accepted, found);
            return true;
        }
    }
    // Password derivation does not hold the cache mutex or the HTTP event loop.
    if (!same(derive(password, salt, record["iterations"].get<int>()), expected))
        return false;
    {
        std::lock_guard<std::mutex> guard(mutex);
        accepted.remove(key);
        accepted.push_front(key);
        if (accepted.size() > 128)
            accepted.pop_back();
    }
    return true;
}
} // namespace
json make_password_record(const json &value) {
    if (value.is_null())
        return nullptr;
    require(value.is_string(), "password must be a string or null");
    const auto password = value.get<std::string>();
    require(!password.empty() && password.size() <= 256,
            "password must contain 1..256 UTF-8 bytes; use null to clear");
    for (unsigned char c : password)
        require(c >= 32 && c != 127, "password must not contain control characters");
    std::string salt(16, '\0');
    if (RAND_bytes(reinterpret_cast<unsigned char *>(salt.data()), salt.size()) != 1)
        throw Error(503, "authorization_unavailable", "Cannot generate password salt");
    return {{"algorithm", "pbkdf2-sha256"},
            {"iterations", iterations},
            {"salt", hex(salt)},
            {"hash", hex(derive(password, salt, iterations))}};
}
bool set_project_password(Store &store, const json &record) {
    auto existing = store.sql("SELECT value FROM metadata WHERE key='authorization'");
    const bool found = existing.step();
    if (record.is_null()) {
        if (!found)
            return false;
        store.exec("DELETE FROM metadata WHERE key='authorization'");
    } else {
        auto write = store.sql("INSERT INTO metadata(key,value) VALUES('authorization',?) ON "
                               "CONFLICT(key) DO UPDATE SET value=excluded.value");
        write.bind(1, record.dump()).step();
    }
    return true;
}
json authorization_info(Store &store, const std::string &project) {
    auto row = store.sql("SELECT 1 FROM metadata WHERE key='authorization'");
    return {{"enabled", row.step()}, {"username", project}};
}
void authorize_project(const Config &config, const Request &request, const std::string &project,
                       Store &store) {
    const auto value = credentials(request.authorization);
    if (administrator(config, value))
        return;
    const auto record = password_record(store);
    if (record.is_null() && config.auth_user.empty())
        return;
    if (record.is_null() || !value || value->username != project ||
        !verify(record, value->password))
        unauthorized();
}
void authorize_service(const Config &config, const Request &request, bool documentation) {
    if (config.auth_user.empty())
        return;
    const auto value = credentials(request.authorization);
    if (administrator(config, value))
        return;
    if (documentation && value) {
        try {
            valid_name(value->username);
            ProjectDirectory directory(project_directory(config.root, value->username));
            Store store(project_directory(config.root, value->username), false, true);
            const auto record = password_record(store);
            if (!record.is_null() && verify(record, value->password) && directory.current())
                return;
        } catch (const std::exception &) {
        }
    }
    unauthorized();
}
} // namespace xs
