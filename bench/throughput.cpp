#include <algorithm>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <cstdlib>
#include <filesystem>
#include <iomanip>
#include <iostream>
#include <span>
#include <stdexcept>
#include <string>
#include <vector>
import cxxproc;

using namespace std::chrono_literals;

namespace {
using clock_type = std::chrono::steady_clock;
struct samples {
    std::vector<double> ms;
    void print(std::string_view name, std::size_t bytes, std::size_t buffer) {
        std::sort(ms.begin(), ms.end());
        const auto median = ms[ms.size() / 2];
        const auto p95 = ms[std::min(ms.size() - 1, static_cast<std::size_t>(ms.size() * .95))];
        const auto mib_per_second = static_cast<double>(bytes) / (1024.0 * 1024.0) / (median / 1000.0);
        std::cout << name << ',' << buffer << ',' << bytes << ',' << ms.size() << ','
                  << std::fixed << std::setprecision(3) << ms.front() << ',' << median << ',' << p95
                  << ',' << mib_per_second << '\n';
    }
};

void ensure(const cxxproc::result<cxxproc::completion>& result) {
    if (!result) throw std::runtime_error(result.error().message());
    if (!result->success()) throw std::runtime_error("benchmark child did not complete successfully");
}
}

int main(int argc, char** argv) {
    if (argc < 2) { std::cerr << "usage: cxxproc_bench CHILD [MiB_per_stream=16] [repeats=7]\n"; return 2; }
    const std::filesystem::path child = std::filesystem::absolute(argv[1]);
    const auto size = (argc > 2 ? std::stoull(argv[2]) : 16) * 1024 * 1024;
    const auto repeats = argc > 3 ? std::stoul(argv[3]) : 7;
    if (size == 0 || repeats == 0) return 2;
    std::cout << "case,buffer_bytes,transferred_bytes,repeats,min_ms,median_ms,p95_ms,MiB_per_s\n";
    try {
        // One warm-up launch keeps loader initialization out of subsequent samples.
        ensure(cxxproc::run({.program=child, .args={"exit", "0"}}));
        samples launches;
        for (std::size_t i = 0; i < repeats * 5; ++i) {
            const auto start = clock_type::now();
            auto r = cxxproc::run({.program=child, .args={"exit", "0"}});
            const auto end = clock_type::now();
            ensure(r);
            launches.ms.push_back(std::chrono::duration<double, std::milli>(end - start).count());
        }
        launches.print("spawn_wait_three_pipes", 0, 65536);

        for (const bool capture : {false, true}) {
            for (const std::size_t buffer : {4096, 65536, 262144}) {
                samples data;
                for (std::size_t i = 0; i < repeats; ++i) {
                    std::uint64_t observed = 0;
                    cxxproc::io_options options{
                        .timeout=30s, .buffer_size=buffer,
                        .capture_stdout=capture, .capture_stderr=capture,
                        .max_capture_bytes=static_cast<std::size_t>(size)
                    };
                    if (!capture) options.on_output = [&](cxxproc::channel, std::span<const std::byte> chunk) {
                        observed += chunk.size();
                    };
                    const auto start = clock_type::now();
                    auto r = cxxproc::run({.program=child, .args={"flood", std::to_string(size)}}, options);
                    const auto end = clock_type::now();
                    ensure(r);
                    if (r->stdout_bytes + r->stderr_bytes != 2 * size || (!capture && observed != 2 * size))
                        throw std::runtime_error("benchmark data loss");
                    data.ms.push_back(std::chrono::duration<double, std::milli>(end - start).count());
                }
                data.print(capture ? "capture" : "callback_no_capture", 2 * size, buffer);
            }
        }
    } catch (const std::exception& e) { std::cerr << e.what() << '\n'; return 1; }
}
