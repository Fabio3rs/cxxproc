#include <chrono>
#include <filesystem>
#include <iostream>
#include <string>
#include <vector>
import cxxproc;

using namespace std::chrono_literals;

int main(int argc, char** argv) {
    if (argc < 2) {
        std::cerr << "usage: cxxproc_capture PROGRAM [ARG...]\n";
        return 2;
    }
    cxxproc::command cmd{.program=argv[1]};
    for (int i = 2; i < argc; ++i) cmd.args.emplace_back(argv[i]);
    auto result = cxxproc::run(cmd, {.timeout=10s});
    if (!result) {
        std::cerr << result.error().message() << '\n';
        return 1;
    }
    std::cout << result->out;
    std::cerr << result->err;
    if (result->stdout_truncated || result->stderr_truncated)
        std::cerr << "[capture reached its configured limit]\n";
    if (result->failure) std::cerr << result->failure->message() << '\n';
    return result->success() ? 0 : 1;
}
