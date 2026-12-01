#include "pinyin.hpp"
#include <algorithm>
#include <iostream>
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
int main() {
    try {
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
