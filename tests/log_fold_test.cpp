// The log folding of runtime/src/log_fold.hpp. No game needed: c++ -std=c++20 -Iruntime/src tests/log_fold_test.cpp
#include "log_fold.hpp"

#include <cstdio>
#include <string>
#include <vector>

int main() {
    std::vector<std::string> out;
    const auto put = [&](const std::string &s) { out.push_back(s); };
    ps2::LineFold fold;
    int failed = 0;
    const auto check = [&](const char *what, const std::vector<std::string> &want) {
        if (out != want) {
            ++failed;
            std::fprintf(stderr, "FAIL: %s\n", what);
            for (const auto &s : out) std::fprintf(stderr, "  got: %s\n", s.c_str());
        }
        out.clear();
    };

    fold.line("a", put);
    fold.line("b", put);
    fold.line("a", put);
    fold.line("a", put);
    fold.line("c", put);
    check("different lines and a line that comes twice stay as they are", {"a", "b", "a", "a", "c"});

    for (int i = 0; i < 1500; ++i) fold.line("m", put);
    check("a repeated line: twice, then counts", {"m", "m", "(10 times: m)", "(100 times: m)", "(1000 times: m)"});
    fold.line("d", put);
    check("the count comes before the next line", {"(1500 times: m)", "d"});

    for (int i = 0; i < 10; ++i) fold.line("m", put);
    fold.end(put);
    check("a count just said is not said again", {"m", "m", "(10 times: m)"});
    fold.line("m", put);
    fold.line("m", put);
    fold.line("m", put);
    fold.end(put);
    check("other output in between: the count, then a fresh start", {"m", "m", "(3 times: m)"});
    fold.line("m", put);
    check("after end the line is printed again", {"m"});

    std::vector<unsigned> listed, counted;
    for (unsigned n = 1; n <= 20000; ++n) {
        if (ps2::list_bad_address(n)) listed.push_back(n);
        else if (ps2::round_count(n)) counted.push_back(n);
    }
    if (listed.size() != 20 || listed.front() != 1 || listed.back() != 20 || counted != std::vector<unsigned>{100, 1000, 10000}) {
        ++failed;
        std::fprintf(stderr, "FAIL: bad addresses: %u listed, %u counts\n", static_cast<unsigned>(listed.size()), static_cast<unsigned>(counted.size()));
    }
    std::printf("log fold test: %d failed\n", failed);
    return failed == 0 ? 0 : 1;
}
