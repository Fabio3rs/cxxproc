#include <chrono>
#include <filesystem>
#include <iostream>
#include <string>
#include <utility>
import cxxproc.iostream;

using namespace std::chrono_literals;

// Run with the bundled test fixture: cxxproc_interactive /path/to/cxxproc_test_child
int main(int argc, char** argv) {
    if (argc != 2) return 2;
    auto child = cxxproc::spawn({
        .program=argv[1], .args={"lines"},
        .err=cxxproc::redirect::inherit()
    });
    if (!child) { std::cerr << child.error().message() << '\n'; return 1; }

    cxxproc::pipe_ostream input{child->take_stdin(), {.buffer_size=8192, .io_timeout=2s}};
    cxxproc::pipe_istream output{child->take_stdout(), {.io_timeout=2s}};
    input.exceptions(std::ios::badbit | std::ios::failbit);
    output.exceptions(std::ios::badbit);
    try {
        // This fixture implements request/reply with short, flushed messages.
        // Arbitrary bulk duplex traffic belongs in communicate().
        input << "hello from a C++ stream\n" << std::flush;
        std::string line;
        if (!std::getline(output, line)) return 1;
        std::cout << line << '\n';
        auto closed = input.close();
        if (!closed) { std::cerr << closed.error().message() << '\n'; return 1; }
        auto status = child->wait(2s);
        if (!status) { std::cerr << status.error().message() << '\n'; return 1; }
        return status->success() ? 0 : 1;
    } catch (const std::exception& e) {
        std::cerr << e.what() << '\n';
        return 1;
    }
}
