#include <array>
#include <chrono>
#include <cstddef>
#include <ctime>
#include <filesystem>
#include <iostream>
#include <optional>
#include <span>
#include <stdexcept>
#include <stop_token>
#include <system_error>
#include <thread>
#include <utility>

import cxxproc.async;

using namespace std::chrono_literals;
using clock_type = std::chrono::steady_clock;

void require(bool condition, const char* message) {
    if (!condition) throw std::runtime_error(message);
}

template<class T>
T must(cxxproc::result<T> result) {
    if (!result) throw std::runtime_error(result.error().message());
    return std::move(*result);
}

void must(cxxproc::result<void> result) {
    if (!result) throw std::runtime_error(result.error().message());
}

int main(int argc, char** argv) try {
    if (argc != 2) return 2;
    const auto fixture = std::filesystem::absolute(argv[1]);
    auto child = must(cxxproc::spawn({.program = fixture, .args = {"echo"}}));
    auto output = child.take_stdout();
    auto input = child.take_stdin();
    std::array<std::byte, 3> data{std::byte{0}, std::byte{0x7f}, std::byte{0xff}};
    auto loop = must(cxxproc::async_loop::create());
    std::array<std::byte, 3> received{};
    std::size_t position = 0;
    const auto deadline = clock_type::now() + 2s;
    auto read_chunk = [&](auto& self) -> void {
        must(loop.async_read_some(output, std::span(received).subspan(position),
            [&](auto result) {
                const auto count = must(std::move(result));
                require(count > 0, "unexpected EOF");
                position += count;
                if (position < received.size()) self(self);
            }, {.deadline = deadline}));
    };
    read_chunk(read_chunk);
    require(!must(loop.poll_one()), "read should be pending");
    auto duplicate = loop.async_read_some(output, received, [](auto) {});
    require(!duplicate && duplicate.error().code == std::errc::device_or_resource_busy,
            "duplicate registration");
    must(loop.async_write_some(input, data, [&](auto result) {
        require(must(std::move(result)) == data.size(), "short write");
        input.close();
    }, {.deadline = deadline}));
    std::optional<cxxproc::exit_status> status;
    if (child.native_handle() != cxxproc::invalid_native_handle)
        must(loop.async_wait(child, [&](auto result) { status = must(std::move(result)); }, {.deadline = deadline}));
    while (must(loop.run_one())) {}
    if (!status) status = must(child.wait(2s));
    require(received == data && status->success(), "async echo or wait failed");
    must(loop.async_read_some(output, received,
        [](auto result) { require(must(std::move(result)) == 0, "EOF callback"); }, {.deadline = deadline}));
    require(must(loop.run_one()), "EOF wasn't dispatched");

    auto idle = must(cxxproc::spawn({.program = fixture, .args = {"echo"}}));
    auto idle_output = idle.take_stdout();
    bool timed_out = false;
    const auto expires = clock_type::now() + 150ms;
    must(loop.async_read_some(idle_output, received, [&](auto result) {
        timed_out = !result && result.error().code == std::errc::timed_out;
    }, {.deadline = expires}));
    require(loop.next_deadline() == expires, "external deadline");
    const auto idle_cpu = std::clock();
    require(must(loop.run_one()) && timed_out, "missing deadline");
    const auto finished_cpu = std::clock();
    require(clock_type::now() >= expires, "idle reactor expired before the absolute deadline");
    require(idle_cpu != std::clock_t(-1) && finished_cpu != std::clock_t(-1) &&
            finished_cpu - idle_cpu < CLOCKS_PER_SEC / 10, "idle reactor consumed CPU while waiting");
    std::stop_source stop;
    bool cancelled = false;
    must(loop.async_read_some(idle_output, received, [&](auto result) {
        cancelled = !result && result.error().code == std::errc::operation_canceled;
    }, {.deadline = clock_type::now() + 2s, .stop = stop.get_token()}));
    std::jthread canceller([&] { stop.request_stop(); });
    require(must(loop.run_one()) && cancelled, "stop did not wake event loop");
    {
        auto abandoned = must(cxxproc::async_loop::create());
        must(abandoned.async_read_some(idle_output, received,
            [](auto) { std::terminate(); }));
    }
    idle.close_stdin();
    require(must(idle.wait(2s)).success(), "idle child cleanup");
    return 0;
} catch (const std::exception& e) {
    std::cerr << e.what() << '\n';
    return 1;
}
