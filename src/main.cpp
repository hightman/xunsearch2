#include "storage.hpp"
#include "scws_context.hpp"
#include "search_log.hpp"
#include "process_title.hpp"
#include <sys/file.h>
#include <fcntl.h>
#include <unistd.h>
#include <signal.h>
#include <sys/stat.h>
#include <iostream>
#include <cstdlib>
#include <climits>
#include <xapian.h>
#include <arpa/inet.h>
namespace {
int option_number(const std::string &value, int low, int high) {
    std::size_t used = 0;
    long n = std::stol(value, &used);
    if (used != value.size() || n < low || n > high)
        throw std::runtime_error("Numeric option out of range");
    return static_cast<int>(n);
}
} // namespace
int main(int argc, char **argv) {
    try {
        xs::initialize_process_title(argc, argv);
        signal(SIGPIPE, SIG_IGN);
        if (argc > 1 &&
            (std::string(argv[1]) == "--import" || std::string(argv[1]) == "--prepare-reset" ||
             std::string(argv[1]) == "--publish-index")) {
            signal(SIGTERM, SIG_DFL);
            signal(SIGINT, SIG_DFL);
            sigset_t unblocked;
            sigemptyset(&unblocked);
            sigaddset(&unblocked, SIGTERM);
            sigaddset(&unblocked, SIGINT);
            sigprocmask(SIG_UNBLOCK, &unblocked, nullptr);
        }
        if (argc == 9 && std::string(argv[1]) == "--prepare-reset") {
            const std::string root = argv[2], project = argv[3], identity = argv[4];
            const int generation = std::stoi(argv[5]);
            const auto sequence = std::stoll(argv[6]);
            const auto owner = std::stoi(argv[7]);
            const std::string delta_id = argv[8];
            xs::set_process_title("importer reset " + project);
            return xs::prepare_reset(root, project, identity, generation, sequence, owner,
                                     delta_id);
        }
        if (argc == 9 && std::string(argv[1]) == "--publish-index") {
            const std::string root = argv[2], project = argv[3], name = argv[4], identity = argv[5],
                              publication = argv[7];
            const auto epoch = std::stoll(argv[6]);
            const auto owner = std::stoi(argv[8]);
            xs::set_process_title("importer publish " + project);
            return xs::publish_index(root, project, name, identity, epoch, publication, owner);
        }
        if (argc == 12 && std::string(argv[1]) == "--import") {
            const std::string root = argv[2], project = argv[3], database = argv[4];
            const auto epoch = std::stoll(argv[5]);
            const std::string identity = argv[6];
            const auto owner = std::stoi(argv[7]);
            const std::string writer_nonce = argv[8];
            const std::string mode = argv[9];
            const bool archive = mode == "archive", candidates = mode == "candidates";
            const int log_retention_days = option_number(argv[10], 1, 3660);
            xs::configure_log_timezone(argv[11]);
            xs::set_process_title(std::string(archive      ? "importer archive "
                                              : candidates ? "importer candidates "
                                                           : "importer ") +
                                  project + "/" + database);
            return xs::run_importer(root, project, database, epoch, identity, owner, writer_nonce,
                                    archive, log_retention_days, candidates);
        }
        xs::Config config;
        std::string executable = argv[0];
        if (executable.find('/') == std::string::npos) {
            std::string paths = std::getenv("PATH") ? std::getenv("PATH") : "";
            std::size_t start = 0;
            while (start <= paths.size()) {
                auto end = paths.find(':', start);
                if (end == std::string::npos)
                    end = paths.size();
                auto candidate = xs::fs::path(paths.substr(start, end - start)) / executable;
                if (access(candidate.c_str(), X_OK) == 0) {
                    executable = candidate.string();
                    break;
                }
                start = end + 1;
            }
        }
        config.executable = xs::fs::canonical(executable).string();
        for (int i = 1; i < argc; ++i) {
            std::string arg = argv[i];
            if (arg == "--help") {
                std::cout
                    << "xunsearch2 [--data DIR] [--host IPv4] [--port PORT] [--query-threads N] "
                       "[--workers N] [--control-threads N] [--queue-capacity N] [--importers "
                       "N] [--query-timeout-ms N] [--query-cancel-grace-ms N] [--worker-drain-ms "
                       "N] [--import-documents N] [--import-bytes N] [--import-idle-ms N] "
                       "[--import-max-wait-ms N] [--candidate-update-seconds N] "
                       "[--candidate-full-seconds N] [--log-flush-seconds N] [--log-retention-days "
                       "N] "
                       "[--log-timezone "
                       "local|UTC] [--archive-documents N] "
                       "[--archive-bytes "
                       "N]\nDefaults: host 127.0.0.1, port 8380, data "
                       "./data; import documents 1000, bytes 1048576, idle 1000 ms, max wait 5000 "
                       "ms; archive documents 100000, bytes 268435456 (0 disables "
                       "criterion); log flush 60 seconds, retention 30 days (local "
                       "timezone); query deadline 60000 ms (0 disables), cancellation grace "
                       "5000 ms, retiring worker drain 30000 ms\nOptional "
                       "environment: XS_ADMIN_USER and XS_ADMIN_PASSWORD (both required)\n";
                return 0;
            }
            if (arg == "--version") {
                std::cout << "xunsearch2 0.1.0\n";
                return 0;
            }
            if (i + 1 >= argc)
                throw std::runtime_error("Missing value for " + arg);
            std::string value = argv[++i];
            if (arg == "--data")
                config.root = value;
            else if (arg == "--host")
                config.host = value;
            else if (arg == "--port")
                config.port = option_number(value, 0, 65535);
            else if (arg == "--workers")
                config.workers = option_number(value, 1, 32);
            else if (arg == "--query-threads")
                config.query_threads = option_number(value, 1, 64);
            else if (arg == "--control-threads")
                config.control_threads = option_number(value, 1, 16);
            else if (arg == "--queue-capacity")
                config.capacity = option_number(value, 1, 4096);
            else if (arg == "--query-timeout-ms")
                config.query_timeout_ms = option_number(value, 0, 3600000);
            else if (arg == "--query-cancel-grace-ms")
                config.query_cancel_grace_ms = option_number(value, 0, 600000);
            else if (arg == "--worker-drain-ms")
                config.worker_drain_ms = option_number(value, 1, 600000);
            else if (arg == "--importers")
                config.importers = option_number(value, 1, 32);
            else if (arg == "--import-documents")
                config.import_policy.documents = option_number(value, 1, 5000000);
            else if (arg == "--import-bytes")
                config.import_policy.bytes = option_number(value, 1, 64 * 1024 * 1024);
            else if (arg == "--import-idle-ms")
                config.import_policy.idle_ms = option_number(value, 0, 3600000);
            else if (arg == "--candidate-update-seconds")
                config.candidate_update_seconds = option_number(value, 1, 2592000);
            else if (arg == "--candidate-full-seconds")
                config.candidate_full_seconds = option_number(value, 1, 2592000);
            else if (arg == "--log-flush-seconds")
                config.log_flush_seconds = option_number(value, 1, 3600);
            else if (arg == "--log-timezone")
                config.log_timezone = value;
            else if (arg == "--log-retention-days")
                config.log_retention_days = option_number(value, 1, 3660);
            else if (arg == "--archive-documents")
                config.archive_documents = option_number(value, 0, 1000000000);
            else if (arg == "--archive-bytes")
                config.archive_bytes = option_number(value, 0, INT_MAX);
            else if (arg == "--import-max-wait-ms")
                config.import_policy.max_wait_ms = option_number(value, 1, 3600000);
            else
                throw std::runtime_error("Unknown option: " + arg);
        }
        xs::configure_log_timezone(config.log_timezone);
        const char *user = std::getenv("XS_ADMIN_USER"),
                   *password = std::getenv("XS_ADMIN_PASSWORD");
        if ((user == nullptr) != (password == nullptr))
            throw std::runtime_error("Set both XS_ADMIN_USER and XS_ADMIN_PASSWORD");
        if (user) {
            config.auth_user = user;
            config.auth_password = password;
            if (config.auth_user.empty() || config.auth_password.empty() ||
                config.auth_user.find(':') != std::string::npos)
                throw std::runtime_error("Invalid Basic credentials");
        }
        in_addr parsed{};
        if (inet_pton(AF_INET, config.host.c_str(), &parsed) != 1)
            throw std::runtime_error("--host currently requires an IPv4 address literal");
        umask(0077);
        xs::fs::create_directories(config.root);
        config.root = xs::fs::canonical(config.root);
        int lock = open((config.root / "server.lock").c_str(), O_CREAT | O_RDWR | O_CLOEXEC, 0600);
        if (lock < 0 || flock(lock, LOCK_EX | LOCK_NB) != 0)
            throw std::runtime_error("Data directory is already in use or cannot be locked");
        if (xs::fs::exists(config.root / ".restore-incomplete"))
            throw std::runtime_error(
                "Data restore is incomplete; restore again into a new directory");
        if (xs::fs::exists(config.root / "backup-manifest.json"))
            throw std::runtime_error(
                "This is a backup; restore it into a new data directory first");
        int result = xs::run_master(config, lock);
        close(lock);
        return result;
    } catch (const Xapian::Error &e) {
        std::cerr << "xunsearch2: " << e.get_description() << '\n';
        return 1;
    } catch (const std::exception &e) {
        std::cerr << "xunsearch2: " << e.what() << '\n';
        return 1;
    } catch (...) {
        std::cerr << "xunsearch2: unexpected failure\n";
        return 1;
    }
}
