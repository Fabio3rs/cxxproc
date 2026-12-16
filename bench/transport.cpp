#include <algorithm>
#include <array>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <ctime>
#include <exception>
#include <filesystem>
#include <iomanip>
#include <iostream>
#include <latch>
#include <optional>
#include <span>
#include <stdexcept>
#include <stop_token>
#include <string>
#include <string_view>
#include <system_error>
#include <thread>
#include <utility>
#include <vector>

#ifdef _WIN32
#define WIN32_LEAN_AND_MEAN
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#include <psapi.h>
#else
#include <sys/resource.h>
#endif

import cxxproc.buffered;
import cxxproc.pipeline;

namespace {

using namespace std::chrono_literals;
using clock_type = std::chrono::steady_clock;
constexpr auto timeout = 20s;
constexpr std::array<std::size_t, 8> message_sizes{16, 64, 256, 1024, 4096, 65536, 1048576, 16777216};
constexpr std::array<std::size_t, 3> buffer_sizes{4096, 65536, 262144};
constexpr std::string_view delimiter("\0\n", 2);

template<class T>
T must(cxxproc::result<T> result) {
    if (!result) throw std::runtime_error(result.error().message());
    return std::move(*result);
}

void must(cxxproc::result<void> result) {
    if (!result) throw std::runtime_error(result.error().message());
}

void require(bool ok, const char* message) {
    if (!ok) throw std::runtime_error(message);
}

std::optional<double> parent_cpu_us() {
#ifdef _WIN32
    FILETIME created{}, exited{}, kernel{}, user{};
    if (!GetProcessTimes(GetCurrentProcess(), &created, &exited, &kernel, &user)) return {};
    const auto ticks = [](FILETIME time) {
        return (static_cast<std::uint64_t>(time.dwHighDateTime) << 32) | time.dwLowDateTime;
    };
    return static_cast<double>(ticks(kernel) + ticks(user)) / 10.0;
#else
    const auto cpu = std::clock();
    if (cpu == std::clock_t(-1)) return {};
    return static_cast<double>(cpu) * 1e6 / CLOCKS_PER_SEC;
#endif
}

struct timer {
    clock_type::time_point start = clock_type::now();
    std::optional<double> cpu_start = parent_cpu_us();

    double wall_us() const {
        return std::chrono::duration<double, std::micro>(clock_type::now() - start).count();
    }

    std::optional<double> cpu_us() const {
        const auto end = parent_cpu_us();
        if (!cpu_start || !end) return {};
        return *end - *cpu_start;
    }
};

std::optional<std::uint64_t> peak_parent_rss() {
#ifdef _WIN32
    PROCESS_MEMORY_COUNTERS data{};
    data.cb = sizeof(data);
    if (GetProcessMemoryInfo(GetCurrentProcess(), &data, sizeof(data))) return data.PeakWorkingSetSize;
#else
    rusage data{};
    if (::getrusage(RUSAGE_SELF, &data) == 0) return static_cast<std::uint64_t>(data.ru_maxrss) * 1024;
#endif
    return {};
}

template<class T>
T quantile(std::vector<T>& values, std::size_t percentile) {
    std::ranges::sort(values);
    return values[(values.size() * percentile + 99) / 100 - 1];
}

struct samples {
    std::vector<double> wall;
    std::vector<double> cpu;
    std::vector<std::int64_t> child_cpu;
    std::vector<std::uint64_t> child_rss;

    void record(double wall_us, std::optional<double> cpu_us, const std::optional<cxxproc::process_usage>& usage = {}) {
        wall.push_back(wall_us);
        if (cpu_us) cpu.push_back(*cpu_us);
        if (!usage) return;
        if (usage->child.user_cpu && usage->child.kernel_cpu)
            child_cpu.push_back((*usage->child.user_cpu + *usage->child.kernel_cpu).count());
        if (usage->child.peak_resident_bytes) child_rss.push_back(*usage->child.peak_resident_bytes);
    }

    void print(std::string_view scenario, std::size_t payload = 0, std::size_t buffer = 0,
               std::size_t count = 1, std::size_t byte_count = 0) {
        const auto median = quantile(wall, 50);
        const auto p95 = quantile(wall, 95);
        const auto p99 = quantile(wall, 99);
        std::cout << scenario << ',' << payload << ',' << buffer << ',' << count << ',' << byte_count << ','
                  << wall.size() << ',' << median << ',' << p95 << ',' << p99 << ',';
        if (byte_count && median > 0) std::cout << (byte_count * 1e6 / median) / 1048576;
        std::cout << ',';
        if (!cpu.empty()) std::cout << quantile(cpu, 50);
        std::cout << ',';
        if (!child_cpu.empty()) std::cout << quantile(child_cpu, 50);
        std::cout << ',';
        if (!child_rss.empty()) std::cout << quantile(child_rss, 50);
        std::cout << ',';
        if (auto peak = peak_parent_rss()) std::cout << *peak;
        std::cout << '\n';
    }
};

cxxproc::command command(const std::filesystem::path& fixture, std::vector<std::string> args) {
    return {.program = fixture, .args = std::move(args), .err = cxxproc::redirect::inherit()};
}

void read_exactly(cxxproc::pipe_reader& reader, std::span<std::byte> target) {
    const auto until = clock_type::now() + timeout;
    while (!target.empty()) {
        const auto remaining = std::chrono::ceil<cxxproc::milliseconds>(until - clock_type::now());
        require(remaining > 0ms, "read deadline");
        const auto size = must(reader.read_some(target, remaining));
        require(size > 0, "unexpected EOF");
        target = target.subspan(size);
    }
}

void lifecycle(const std::filesystem::path& fixture, std::size_t repeats) {
    samples launch, eof_exit, forced_exit, cancel_wait;
    for (std::size_t i = 0; i <= repeats; ++i) {
        auto spec = command(fixture, {"count"});
        spec.collect_usage = true;
        const timer spawn_timer;
        auto child = must(cxxproc::spawn(spec));
        const auto spawn_wall = spawn_timer.wall_us();
        const auto spawn_cpu = spawn_timer.cpu_us();

        const timer close_timer;
        child.close_stdin();
        require(must(child.wait(timeout)).success(), "EOF exit failed");
        const auto close_wall = close_timer.wall_us();
        const auto close_cpu = close_timer.cpu_us();

        auto sleeper = must(cxxproc::spawn(command(fixture, {"sleep", "30000"})));
        std::array<std::byte, 6> ready{};
        read_exactly(sleeper.stdout_pipe(), ready);
        std::latch entering(1);
        std::stop_source stop;
        cxxproc::result<cxxproc::exit_status> cancelled;
        std::jthread waiter([&] {
            entering.count_down();
            cancelled = sleeper.wait(timeout, stop.get_token());
        });
        entering.wait();
        const timer cancellation;
        stop.request_stop();
        waiter.join();
        const auto cancel_wall = cancellation.wall_us();
        const auto cancel_cpu = cancellation.cpu_us();
        require(!cancelled && cancelled.error().code == std::errc::operation_canceled, "wait did not cancel");

        const timer killing;
        must(sleeper.terminate());
        const auto status = must(sleeper.wait(timeout));
        const auto kill_wall = killing.wall_us();
        const auto kill_cpu = killing.cpu_us();
        require(!status.success(), "terminated sleeper exited normally");
        if (i == 0) continue;
        launch.record(spawn_wall, spawn_cpu);
        eof_exit.record(close_wall, close_cpu, child.usage());
        forced_exit.record(kill_wall, kill_cpu);
        cancel_wait.record(cancel_wall, cancel_cpu);
    }
    launch.print("spawn");
    eof_exit.print("eof_and_wait");
    forced_exit.print("terminate_and_wait");
    cancel_wait.print("cancel_wait_and_join");
}

enum class framing { raw, fixed, delimited };

void round_trip(const std::filesystem::path& fixture, std::string_view payload, std::size_t chunk,
                std::size_t repeats, framing frame) {
    std::string request(payload);
    if (frame == framing::delimited) request.append(delimiter);
    auto child = must(cxxproc::spawn(command(fixture, {"frame_echo", std::to_string(request.size())})));
    auto input = child.take_stdin();
    auto output = child.take_stdout();
    std::optional<cxxproc::buffered_reader> buffered;
    if (frame != framing::raw) buffered.emplace(std::move(output), chunk);
    std::vector<std::byte> storage(payload.size());
    samples measured;
    for (std::size_t i = 0; i <= repeats; ++i) {
        const timer clock;
        must(input.write_all(request, timeout));
        std::span<const std::byte> reply = storage;
        if (frame == framing::raw) {
            read_exactly(output, storage);
        } else if (frame == framing::fixed) {
            require(must(buffered->read_exactly(storage, {.timeout = timeout})), "short fixed frame");
        } else {
            const auto result = must(buffered->read_until(delimiter, request.size(), {.timeout = timeout}));
            require(result.delimiter_found, "missing delimiter");
            reply = result.bytes;
        }
        const auto wall = clock.wall_us();
        const auto cpu = clock.cpu_us();
        require(std::string_view(reinterpret_cast<const char*>(reply.data()), reply.size()) == payload, "echo mismatch");
        if (i != 0) measured.record(wall, cpu);
    }
    input.close();
    require(must(child.wait(timeout)).success(), "persistent child exit failed");
    const auto name = frame == framing::raw ? "round_trip" : frame == framing::fixed ? "fixed_frame" : "delimited_frame";
    measured.print(name, payload.size(), chunk, 1, 2 * request.size());
}

void transfer(const std::filesystem::path& fixture, std::string_view payload, std::size_t repeats, bool duplex) {
    samples measured;
    const auto batches = std::max<std::size_t>(1, (256 * 1024) / payload.size());
    const auto total = batches * payload.size();
    std::vector<std::byte> reply(duplex ? payload.size() : 0);
    for (std::size_t i = 0; i <= repeats; ++i) {
        auto spec = command(fixture, {duplex ? "echo" : "count"});
        spec.collect_usage = true;
        auto child = must(cxxproc::spawn(spec));
        auto input = child.take_stdin();
        auto output = child.take_stdout();
        cxxproc::buffered_reader reader(std::move(output));
        std::exception_ptr write_error;
        auto write = [&] {
            try {
                for (std::size_t batch = 0; batch < batches; ++batch) must(input.write_all(payload, timeout));
            } catch (...) { write_error = std::current_exception(); }
            input.close();
        };
        const timer clock;
        if (duplex) {
            std::jthread writer(write);
            for (std::size_t batch = 0; batch < batches; ++batch) {
                require(must(reader.read_exactly(reply, {.timeout = timeout})), "short duplex frame");
                require(std::string_view(reinterpret_cast<const char*>(reply.data()), reply.size()) == payload,
                        "duplex data mismatch");
            }
            writer.join();
        } else {
            write();
            const auto line = must(reader.read_line(64, {.timeout = timeout}));
            require(line.delimiter_found &&
                    std::string_view(reinterpret_cast<const char*>(line.bytes.data()), line.bytes.size()) ==
                        std::to_string(total), "one-way byte count mismatch");
        }
        const auto wall = clock.wall_us();
        const auto cpu = clock.cpu_us();
        if (write_error) std::rethrow_exception(write_error);
        require(must(child.wait(timeout)).success(), "streaming child exit failed");
        if (i != 0) measured.record(wall, cpu, child.usage());
    }
    measured.print(duplex ? "duplex_steady" : "one_way_steady", payload.size(), 8192, 1, total * (duplex ? 2 : 1));
}

void pipelines(const std::filesystem::path& fixture, std::string_view payload, std::size_t repeats) {
    for (std::size_t count : {2, 4}) {
        std::vector<cxxproc::pipeline_stage> stages(count, {command(fixture, {"echo"})});
        samples measured;
        for (std::size_t i = 0; i <= repeats; ++i) {
            const timer clock;
            auto outcome = must(cxxproc::pipeline(stages, {.input = payload, .timeout = timeout,
                .pipefail = true, .max_capture_bytes = payload.size()}));
            const auto wall = clock.wall_us();
            const auto cpu = clock.cpu_us();
            require(outcome.success() && outcome.stages.back().out == payload, "pipeline data mismatch");
            if (i != 0) measured.record(wall, cpu);
        }
        measured.print("pipeline_end_to_end", payload.size(), 65536, count, payload.size());
    }
}

} // namespace

int main(int argc, char** argv) try {
    if (argc < 2 || argc > 3) {
        std::cerr << "usage: cxxproc_transport_bench CHILD [repeats=21]\n";
        return 2;
    }
    const auto fixture = std::filesystem::absolute(argv[1]);
    const auto repeats = argc == 3 ? std::stoul(argv[2]) : 21;
    if (repeats < 1 || repeats > 100000) return 2;
    std::cout << std::fixed << std::setprecision(3)
              << "case,message_bytes,buffer_bytes,processes,transferred_bytes,samples,median_us,p95_us,p99_us,"
                 "MiB_per_s,parent_cpu_median_us,child_lifetime_cpu_median_us,child_peak_rss_median_bytes,"
                 "parent_peak_rss_to_date_bytes\n";
    lifecycle(fixture, repeats);
    for (const auto size : message_sizes) {
        std::string payload(size, 'x');
        round_trip(fixture, payload, 0, repeats, framing::raw);
        for (const auto chunk : buffer_sizes) {
            round_trip(fixture, payload, chunk, repeats, framing::fixed);
            round_trip(fixture, payload, chunk, repeats, framing::delimited);
        }
        transfer(fixture, payload, repeats, false);
        transfer(fixture, payload, repeats, true);
        pipelines(fixture, payload, repeats);
    }
    return 0;
} catch (const std::exception& e) {
    std::cerr << e.what() << '\n';
    return 1;
}
