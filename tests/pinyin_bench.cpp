#include "pinyin.hpp"
#include <chrono>
#include <iostream>
#include <sys/resource.h>
#ifdef __APPLE__
#include <malloc/malloc.h>
#endif
using Clock = std::chrono::steady_clock;
std::size_t heap() {
#ifdef __APPLE__
    malloc_statistics_t stats{};
    malloc_zone_statistics(nullptr, &stats);
    return stats.size_in_use;
#else
    return 0;
#endif
}
int main(int argc, char **argv) {
    auto before = heap();
    auto start = Clock::now();
    auto first = xs::phonetics("重庆银行音乐南京西安");
    auto end = Clock::now();
    auto after = heap();
    const char *texts[] = {"重庆",         "银行",   "音乐",     "西安",
                           "南京iPhone16", "重阳节", "nán jīng", "nanjing"};
    std::size_t sum = 0;
    int rounds = argc > 1 ? std::stoi(argv[1]) : 2000;
    auto warm = Clock::now();
    for (int n = 0; n < rounds; ++n)
        for (auto text : texts)
            for (auto &v : xs::phonetics(text))
                sum += v.full.size();
    auto done = Clock::now();
    rusage usage{};
    getrusage(RUSAGE_SELF, &usage);
    std::cout << "{\"first_us\":" << std::chrono::duration<double, std::micro>(end - start).count()
              << ",\"heap_delta\":" << (after - before) << ",\"warm_us_per_call\":"
              << std::chrono::duration<double, std::micro>(done - warm).count() / (rounds * 8)
              << ",\"rss_peak_bytes\":"
              << (
#ifdef __APPLE__
                     usage.ru_maxrss
#else
                     usage.ru_maxrss * 1024
#endif
                     )
              << ",\"checksum\":" << sum << "}\n";
}
