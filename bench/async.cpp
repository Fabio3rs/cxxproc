#include <algorithm>
#include <array>
#include <chrono>
#include <cstddef>
#include <filesystem>
#include <iomanip>
#include <iostream>
#include <span>
#include <stdexcept>
#include <string>
#include <thread>
#include <utility>
#include <vector>

import cxxproc.async;

namespace {
using namespace std::chrono_literals;
using clock_type = std::chrono::steady_clock;
constexpr std::size_t bytes = 64 * 1024;
constexpr std::size_t chunk = 16 * 1024;

template<class T>
T must(cxxproc::result<T> result) {
    if (!result) throw std::runtime_error(result.error().message());
    return std::move(*result);
}

void must(cxxproc::result<void> result) {
    if (!result) throw std::runtime_error(result.error().message());
}

bool epoll_round(std::span<cxxproc::process> children) {
    struct stream {
        std::array<std::byte, chunk> buffer{};
        std::size_t count = 0;
    };
    std::vector<std::array<stream, 2>> streams(children.size());
    auto loop = must(cxxproc::async_loop::create());
    const cxxproc::async_options settings{.deadline = clock_type::now() + 10s};
    std::size_t exits = 0;
    auto read = [&](auto& self, cxxproc::pipe_reader& reader, stream& channel) -> void {
        must(loop.async_read_some(reader, channel.buffer, [&, reader_ptr = &reader, channel_ptr = &channel](auto r) {
            const auto n = must(std::move(r));
            channel_ptr->count += n;
            if (n) self(self, *reader_ptr, *channel_ptr);
        }, settings));
    };
    for (std::size_t i = 0; i < children.size(); ++i) {
        auto& child = children[i];
        read(read, child.stdout_pipe(), streams[i][0]);
        read(read, child.stderr_pipe(), streams[i][1]);
        must(loop.async_wait(child, [&](auto r) {
            if (must(std::move(r)).success()) ++exits;
        }, settings));
    }
    while (must(loop.run_one())) {}
    return exits == children.size() && std::ranges::all_of(streams, [](const auto& pair) {
        return pair[0].count == bytes && pair[1].count == bytes;
    });
}

bool threaded_round(std::span<cxxproc::process> children) {
    std::vector<unsigned char> success(children.size());
    std::vector<std::jthread> workers;
    workers.reserve(children.size());
    for (std::size_t i = 0; i < children.size(); ++i)
        workers.emplace_back([&, i] {
            const auto result = children[i].communicate({
                .timeout = 10s, .buffer_size = chunk,
                .capture_stdout = false, .capture_stderr = false
            });
            success[i] = result && result->success() && result->stdout_bytes == bytes && result->stderr_bytes == bytes;
        });
    workers.clear();
    return std::ranges::all_of(success, [](auto ok) { return ok; });
}
} // namespace

int main(int argc, char** argv) try {
    if (argc < 2 || argc > 3) return 2;
    const auto fixture = std::filesystem::absolute(argv[1]);
    const auto repeats = argc == 3 ? std::stoul(argv[2]) : 15;
    if (repeats == 0) return 2;
    std::cout << "method,processes,bytes_per_stream,samples,median_ms,p95_ms,p99_ms\n";
    for (std::size_t count : {1, 8, 32}) {
        for (auto round : {epoll_round, threaded_round}) {
            std::vector<double> times;
            for (std::size_t trial = 0; trial <= repeats; ++trial) {
                std::vector<cxxproc::process> children;
                children.reserve(count);
                for (std::size_t i = 0; i < count; ++i)
                    children.push_back(must(cxxproc::spawn({
                        .program = fixture, .args = {"flood", std::to_string(bytes)}, .in = cxxproc::redirect::null()
                    })));
                const auto start = clock_type::now();
                if (!round(children)) throw std::runtime_error("invalid async benchmark result");
                if (trial != 0) times.push_back(std::chrono::duration<double, std::milli>(clock_type::now() - start).count());
            }
            std::ranges::sort(times);
            const auto quantile = [&](std::size_t percent) { return times[(times.size() * percent + 99) / 100 - 1]; };
            std::cout << (round == epoll_round ? "epoll" : "threads") << ',' << count << ',' << bytes
                      << ',' << repeats << ',' << std::fixed << std::setprecision(3)
                      << quantile(50) << ',' << quantile(95) << ',' << quantile(99) << '\n';
        }
    }
    return 0;
} catch (const std::exception& e) {
    std::cerr << e.what() << '\n';
    return 1;
}
