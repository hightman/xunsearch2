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
#include <fstream>
#include <set>
#include <vector>
#include <climits>
#include <xapian.h>
#include <arpa/inet.h>
namespace {
void print_help() {
    xs::Config defaults;
    defaults.root = XS_DEFAULT_DATA;
    auto option = [](const char *syntax, const char *description, const std::string &limits) {
        std::cout << "  " << syntax << "\n      " << description << "\n";
        if (!limits.empty())
            std::cout << "      " << limits << "\n";
    };
    std::cout << "xunsearch2 - HTTP 内网全文检索服务\n"
                 "用法: xunsearch2 [选项]\n"
                 "配置键与长选项同名，不带 --；数值为十进制整数。ms 为毫秒，bytes 为字节。\n\n"
                 "基本选项:\n";
    option("-h, --help", "显示本帮助并退出，不启动服务。", "");
    option("-c, --config FILE", "读取 key=value 配置；命令行覆盖配置，配置覆盖内置默认值。",
           "默认 " XS_DEFAULT_CONFIG "（不存在时使用内置默认值）；显式指定文件必须存在");
    option("--check-config", "检查配置和选项后退出，不创建数据目录或启动服务。", "");
    option("--version", "显示版本并退出。", "");
    option("--data DIR", "数据根目录，保存项目数据及服务运行文件；同一目录只能启动一个服务。",
           "默认 " + defaults.root.string());
    option("--host IPv4", "监听的 IPv4 地址；0.0.0.0 表示所有 IPv4 网卡，不接受主机名。",
           "默认 " + defaults.host);
    option("--port PORT", "HTTP 监听端口；0 表示由系统分配可用端口。",
           "默认 " + std::to_string(defaults.port) + "；范围 0..65535");
    std::cout << "\n并发与排队:\n";
    option("--workers N", "HTTP worker 进程数；master 和索引协调进程另外运行。",
           "默认 " + std::to_string(defaults.workers) + "；范围 1..32");
    option("--query-threads N", "每个 HTTP worker 的查询处理线程数。",
           "默认 " + std::to_string(defaults.query_threads) + "；范围 1..64");
    option("--control-threads N", "每个 HTTP worker 的控制/写入转发线程数，不增加同库写者数。",
           "默认 " + std::to_string(defaults.control_threads) + "；范围 1..16");
    option("--queue-capacity N", "每个任务队列的等待条数上限，不含执行中的任务；不是全服务总数。",
           "默认 " + std::to_string(defaults.capacity) + "；范围 1..4096；仍受其他内存预算限制");
    option("--importers N", "全服务后台 importer 并发上限，业务导入、日志、归档和候选任务共用。",
           "默认 " + std::to_string(defaults.importers) + "；范围 1..32；同一逻辑库仍为单写者");
    std::cout << "\n查询时限与 worker 退役:\n";
    option("--query-timeout-ms N", "查询类请求的时限，包含排队时间；到期返回 504 并请求协作取消。",
           "默认 " + std::to_string(defaults.query_timeout_ms) +
               " ms；范围 0..3600000；0 关闭查询时限");
    option("--query-cancel-grace-ms N",
           "查询超时后允许执行收尾的时间；仍未结束时启动 worker 替换与退役。",
           "默认 " + std::to_string(defaults.query_cancel_grace_ms) +
               " ms；范围 0..600000；0 不额外等待");
    option("--worker-drain-ms N",
           "旧 worker 停止接收新请求后，允许现有请求排空的时间；到期强制回收。",
           "默认 " + std::to_string(defaults.worker_drain_ms) + " ms；范围 1..600000");
    std::cout << "\n业务导入触发条件:\n"
                 "  以下任一条件满足即可触发；还需等待调度和并发名额，不是完成时限。\n";
    option("--import-documents N", "每个逻辑库待处理文档操作数阈值，批量写入逐篇计数。",
           "默认 " + std::to_string(defaults.import_policy.documents) + "；范围 1..5000000");
    option("--import-bytes N", "每个逻辑库待处理内容的服务计量字节阈值，不等于 HTTP 正文大小。",
           "默认 " + std::to_string(defaults.import_policy.bytes) +
               " bytes (1 MiB)；范围 1..67108864");
    option("--import-idle-ms N", "距离最近一项待处理操作被接受的空闲阈值；不是整个服务的空闲时间。",
           "默认 " + std::to_string(defaults.import_policy.idle_ms) +
               " ms；范围 0..3600000；0 不等待空闲");
    option("--import-max-wait-ms N", "最早待处理操作的等待阈值，使持续提交也能触发导入。",
           "默认 " + std::to_string(defaults.import_policy.max_wait_ms) + " ms；范围 1..3600000");
    std::cout << "\n业务索引自动归档:\n"
                 "  待归档部分非空且达到任一启用阈值时触发；两项均为 0 则关闭自动归档。\n";
    option("--archive-documents N", "待归档部分的有效文档数阈值，不是项目总文档数。",
           "默认 " + std::to_string(defaults.archive_documents) +
               "；范围 0..1000000000；0 关闭此条件");
    option("--archive-bytes N", "待归档部分的文件容量阈值，包含存储开销。",
           "默认 " + std::to_string(defaults.archive_bytes) + " bytes (256 MiB)；范围 0.." +
               std::to_string(INT_MAX) + "；0 关闭此条件");
    std::cout << "\n搜索日志与辅助候选:\n";
    option("--log-flush-seconds N",
           "搜索记录的聚合发送间隔；达到批量阈值可提前发送，不是统计可见时限。",
           "默认 " + std::to_string(defaults.log_flush_seconds) + " 秒；范围 1..3600");
    option("--log-retention-days N", "逐日搜索统计保留天数；累计统计不按此项过期。",
           "默认 " + std::to_string(defaults.log_retention_days) + " 天；范围 1..3660");
    option("--log-timezone local|UTC",
           "搜索统计日期与自然周的时区；local 使用服务本地时区，可通过 TZ 设置。",
           "默认 " + defaults.log_timezone + "；自然周从周一开始");
    option("--candidate-update-seconds N",
           "业务候选及拼音派生的日常增量同步间隔，不是每次写入立即刷新。",
           "默认 " + std::to_string(defaults.candidate_update_seconds) +
               " 秒 (30 分钟)；范围 1..2592000");
    option("--candidate-full-seconds N",
           "业务候选的周期完整校准间隔；首次初始化、重置或资源变化也会触发。",
           "默认 " + std::to_string(defaults.candidate_full_seconds) +
               " 秒 (24 小时)；范围 1..2592000");
    std::cout
        << "\n环境变量:\n"
           "  配置文件可设置 admin-user/admin-password；以下环境变量优先于文件。\n"
           "  XS_ADMIN_USER / XS_ADMIN_PASSWORD\n"
           "      设置全局 Basic "
           "管理员，必须同时设置且非空；均未设置时沿用配置文件，两处均未设置才关闭全局账号。\n"
           "      项目密码由项目 API 单独维护。\n"
           "  TZ\n"
           "      服务本地时区，例如 Asia/Shanghai；未设置时使用系统时区。\n\n"
           "示例:\n"
           "  xunsearch2 -c /etc/xunsearch2.conf --port 8380\n"
           "  xunsearch2 --data ./data --host 127.0.0.1 --port 8380\n"
           "  xunsearch2 --workers 4 --query-threads 8 --importers 4\n\n"
           "运行后浏览 http://127.0.0.1:8380/docs/ 阅读手册，/docs/api/ 调试接口。\n"
           "修改启动参数需重启；向 master 发送 SIGTERM/SIGINT 可优雅停止。\n";
}
std::string trim(const std::string &value) {
    const auto start = value.find_first_not_of(" \t\r");
    return start == std::string::npos
               ? ""
               : value.substr(start, value.find_last_not_of(" \t\r") - start + 1);
}
std::string config_value(const std::string &input) {
    auto value = trim(input);
    if (value.empty())
        return value;
    if (value.front() != '\'' && value.front() != '"') {
        for (std::size_t i = 0; i < value.size(); ++i)
            if (value[i] == '#' && (i == 0 || value[i - 1] == ' ' || value[i - 1] == '\t'))
                return trim(value.substr(0, i));
        return value;
    }
    const char quote = value.front();
    std::string result;
    for (std::size_t i = 1; i < value.size(); ++i) {
        const char c = value[i];
        if (c == quote) {
            const auto rest = trim(value.substr(i + 1));
            if (!rest.empty() && rest.front() != '#')
                throw std::runtime_error("Unexpected text after quoted value");
            return result;
        }
        if (c == '\\' && quote == '"') {
            if (++i >= value.size() || (value[i] != '\\' && value[i] != '"'))
                throw std::runtime_error("Only escaped quote and backslash are supported");
            result += value[i];
        } else {
            result += c;
        }
    }
    throw std::runtime_error("Unterminated quoted value");
}
template <class Apply> void read_config(const xs::fs::path &file, bool required, Apply apply) {
    std::error_code error;
    if (!required) {
        const auto status = xs::fs::symlink_status(file, error);
        if (status.type() == xs::fs::file_type::not_found &&
            (!error || error == std::errc::no_such_file_or_directory))
            return;
    }
    if (!xs::fs::is_regular_file(file, error) || error)
        throw std::runtime_error("Configuration is not a readable regular file: " + file.string());
    if (xs::fs::file_size(file, error) > 65536 || error)
        throw std::runtime_error("Cannot read configuration or configuration exceeds 64 KiB: " +
                                 file.string());
    std::ifstream input(file);
    if (!input)
        throw std::runtime_error("Cannot read configuration: " + file.string());
    std::string line;
    std::set<std::string> seen;
    std::size_t number = 0, bytes = 0;
    while (std::getline(input, line)) {
        ++number;
        try {
            bytes += line.size() + (input.eof() ? 0 : 1);
            if (bytes > 65536 || line.size() > 4096)
                throw std::runtime_error("Configuration exceeds 64 KiB or line exceeds 4096 bytes");
            if (number == 1 && line.compare(0, 3, "\xef\xbb\xbf") == 0)
                line.erase(0, 3);
            line = trim(line);
            if (line.empty() || line.front() == '#')
                continue;
            const auto equal = line.find('=');
            if (equal == std::string::npos)
                throw std::runtime_error("Expected key=value");
            const auto key = trim(line.substr(0, equal));
            if (!seen.insert(key).second)
                throw std::runtime_error("Duplicate configuration key: " + key);
            const auto value = config_value(line.substr(equal + 1));
            for (unsigned char c : value)
                if (c < 32 || c == 127)
                    throw std::runtime_error("Control characters are not allowed in values");
            apply(key, value);
        } catch (const std::exception &e) {
            throw std::runtime_error(file.string() + ":" + std::to_string(number) + ": " +
                                     e.what());
        }
    }
    if (input.bad())
        throw std::runtime_error("Cannot read configuration: " + file.string());
}
int option_number(const std::string &value, int low, int high) {
    if (value.empty() || value.find_first_not_of("0123456789") != std::string::npos)
        throw std::runtime_error("Numeric option must be a decimal integer");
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
        config.root = XS_DEFAULT_DATA;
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
        std::vector<std::pair<std::string, std::string>> arguments;
        xs::fs::path configuration = XS_DEFAULT_CONFIG;
        bool explicit_config = false, check = false, controller = false;
        for (int i = 1; i < argc; ++i) {
            std::string arg = argv[i];
            if (arg == "--help" || arg == "-h") {
                print_help();
                return 0;
            }
            if (arg == "--version") {
                std::cout << "xunsearch2 " PACKAGE_VERSION "\n";
                return 0;
            }
            if (arg == "--check-config") {
                check = true;
                continue;
            }
            if (arg == "--controller-settings") {
                controller = true;
                continue;
            }
            std::string value;
            const auto equal = arg.find('=');
            if (equal != std::string::npos) {
                value = arg.substr(equal + 1);
                arg.resize(equal);
            } else {
                if (i + 1 >= argc)
                    throw std::runtime_error("Missing value for " + arg);
                value = argv[++i];
            }
            if (arg == "-c" || arg == "--config") {
                if (explicit_config || value.empty())
                    throw std::runtime_error("Specify one nonempty configuration file");
                configuration = xs::fs::absolute(value);
                explicit_config = true;
            } else {
                arguments.emplace_back(arg, value);
            }
        }
        std::string log_file, pid_file, timezone;
        int start_timeout = 60, stop_timeout = 60;
        bool file_user = false, file_password = false;
        auto apply = [&](const std::string &arg, const std::string &value) {
            if (arg == "--data")
                config.root = value;
            else if (arg == "--host") {
                in_addr address{};
                if (inet_pton(AF_INET, value.c_str(), &address) != 1)
                    throw std::runtime_error("host requires an IPv4 address literal");
                config.host = value;
            } else if (arg == "--port")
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
            else if (arg == "--log-timezone") {
                if (value != "local" && value != "UTC")
                    throw std::runtime_error("log-timezone must be local or UTC");
                config.log_timezone = value;
            } else if (arg == "--log-retention-days")
                config.log_retention_days = option_number(value, 1, 3660);
            else if (arg == "--archive-documents")
                config.archive_documents = option_number(value, 0, 1000000000);
            else if (arg == "--archive-bytes")
                config.archive_bytes = option_number(value, 0, INT_MAX);
            else if (arg == "--import-max-wait-ms")
                config.import_policy.max_wait_ms = option_number(value, 1, 3600000);
            else
                throw std::runtime_error("Unknown option: " + arg);
        };
        read_config(configuration, explicit_config,
                    [&](const std::string &key, const std::string &value) {
                        const auto directory = xs::fs::absolute(configuration).parent_path();
                        auto path = [&] {
                            if (value.empty())
                                throw std::runtime_error("Empty path: " + key);
                            xs::fs::path result(value);
                            return (result.is_absolute() ? result : directory / result)
                                .lexically_normal()
                                .string();
                        };
                        if (key == "data")
                            config.root = path();
                        else if (key == "log-file")
                            log_file = path();
                        else if (key == "pid-file")
                            pid_file = path();
                        else if (key == "start-timeout")
                            start_timeout = option_number(value, 1, 3600);
                        else if (key == "stop-timeout")
                            stop_timeout = option_number(value, 1, 3600);
                        else if (key == "admin-user" && !controller) {
                            if (value.empty() || value.find(':') != std::string::npos)
                                throw std::runtime_error("Invalid admin-user");
                            config.auth_user = value;
                            file_user = true;
                        } else if (key == "admin-password" && !controller) {
                            if (value.empty())
                                throw std::runtime_error("Empty admin-password");
                            config.auth_password = value;
                            file_password = true;
                        } else if (key == "timezone")
                            timezone = value;
                        else if (!controller)
                            apply("--" + key, value);
                    });
        if (file_user != file_password)
            throw std::runtime_error(configuration.string() +
                                     ": set both admin-user and admin-password");
        for (const auto &argument : arguments)
            apply(argument.first, argument.second);
        if (config.root.empty())
            throw std::runtime_error("Empty data directory");
        config.root = xs::fs::absolute(config.root).lexically_normal();
        if (controller) {
            // Private controller protocol: five plain lines; no credentials or shell evaluation.
            std::cout << config.root.string() << '\n'
                      << (log_file.empty() ? (config.root / "server.log").string() : log_file)
                      << '\n'
                      << (pid_file.empty() ? (config.root / "server.ctl.pid").string() : pid_file)
                      << '\n'
                      << start_timeout << '\n'
                      << stop_timeout << '\n';
            return 0;
        }
        if (!std::getenv("TZ") && !timezone.empty()) {
            if (setenv("TZ", timezone.c_str(), 1) != 0)
                throw std::runtime_error("Cannot set timezone");
        }
        tzset();
        xs::configure_log_timezone(config.log_timezone);
        const char *user = std::getenv("XS_ADMIN_USER"),
                   *password = std::getenv("XS_ADMIN_PASSWORD");
        if ((user == nullptr) != (password == nullptr))
            throw std::runtime_error("Set both XS_ADMIN_USER and XS_ADMIN_PASSWORD");
        if (user) {
            config.auth_user = user;
            config.auth_password = password;
        }
        if (user || !config.auth_user.empty() || !config.auth_password.empty()) {
            if (config.auth_user.empty() || config.auth_password.empty() ||
                config.auth_user.find(':') != std::string::npos)
                throw std::runtime_error("Invalid Basic credentials");
            // "Basic " plus the padded base64 encoding of user:password.
            const auto bytes = config.auth_user.size() + 1 + config.auth_password.size();
            if (6 + 4 * ((bytes + 2) / 3) > 4096)
                throw std::runtime_error(
                    "Administrator credentials exceed Authorization header limit");
        }
        if (check) {
            std::cout << "Configuration OK\n";
            return 0;
        }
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
