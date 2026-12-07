#include "pinyin.hpp"
#include <algorithm>
#include <iostream>
#include <fstream>
#include <thread>
#include <atomic>
#include <stdexcept>
namespace {
void check(bool value, const char *message) {
    if (!value)
        throw std::runtime_error(message);
}
void expect(const std::string &input, const std::string &full, const std::string &initials) {
    auto values = xs::phonetics(input);
    check(std::any_of(values.begin(), values.end(),
                      [&](const auto &v) { return v.full == full && v.initials == initials; }),
          ("Missing pronunciation: " + input + " / " + full + " / " + initials).c_str());
}
} // namespace
int main(int argc, char **argv) {
    try {
        if (argc == 2 && std::string(argv[1]) == "--recipe") {
            std::cout << xs::auxiliary_recipe() << '\n';
            return 0;
        }
        if (argc == 2 && std::string(argv[1]) == "--probe") {
            std::string text;
            while (std::getline(std::cin, text)) {
                const auto values = xs::phonetics(text);
                if (values.empty())
                    std::cout << "\n";
                else
                    std::cout << values.front().full << '\t' << values.front().initials << '\n';
            }
            return 0;
        }
        check(argc == 2, "Expected pronunciation corpus path");
        std::ifstream corpus(argv[1]);
        check(corpus.good(), "Cannot open pronunciation corpus");
        std::string line;
        unsigned cases = 0;
        while (std::getline(corpus, line)) {
            const auto a = line.find('\t'), b = line.find('\t', a + 1);
            check(a != line.npos && b != line.npos, "Invalid pronunciation corpus row");
            expect(line.substr(0, a), line.substr(a + 1, b - a - 1), line.substr(b + 1));
            ++cases;
        }
        check(cases >= 50, "Pronunciation corpus is incomplete");
        std::atomic<bool> concurrent{true};
        std::vector<std::thread> workers;
        for (int i = 0; i < 8; ++i)
            workers.emplace_back([&] {
                for (int j = 0; j < 200; ++j) {
                    const auto value = xs::phonetics("重庆银行行长");
                    if (value.empty() || value.front().full != "chongqingyinhanghangzhang")
                        concurrent = false;
                }
            });
        for (auto &worker : workers)
            worker.join();
        check(concurrent, "Concurrent read-only pronunciation lookup differs");
        check(xs::auxiliary_recipe().find("pinyin-trie-") == 0,
              "Missing table and conversion fingerprint");
        expect("重庆", "chongqing", "cq");
        expect("银行", "yinhang", "yh");
        expect("音乐", "yinyue", "yy");
        expect("西安", "xian", "xa");
        expect("重", "chong", "c");
        expect("重", "zhong", "z");
        expect("南京", "nanjing", "nj");
        expect("nán jīng", "nanjing", "nj");
        expect("南京iPhone16", "nanjingiphone16", "njiphone16");
        expect("女", "nv", "n");
        expect("ǚ", "v", "v");
        check(xs::phonetics("").empty(), "Empty input produced candidates");
        check(xs::phonetics(std::string(513, 'a')).empty(), "Input budget exceeded");
        for (const auto &v : xs::phonetics("长重行长重行长重行"))
            check(v.full.size() < 180, "Unbounded pronunciation expansion");
        check(xs::phonetics("长重行长重行长重行").size() <= 8,
              "Too many pronunciation alternatives");
        const auto north = xs::phonetics("南京");
        check(north.front().fuzzy == "lanjin", "Fuzzy syllable folding failed");
        std::cout << "Pinyin phrases, polyphones, tones, mixed text and budgets: OK\n";
    } catch (const std::exception &e) {
        std::cerr << e.what() << '\n';
        return 1;
    }
}
