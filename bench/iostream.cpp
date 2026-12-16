#include <algorithm>
#include <chrono>
#include <cstddef>
#include <filesystem>
#include <iomanip>
#include <iostream>
#include <stdexcept>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

import cxxproc.iostream;

using namespace std::chrono_literals;

namespace {

template<class T>
T require(cxxproc::result<T> result) {
    if (!result) throw std::runtime_error(result.error().message());
    return std::move(*result);
}

void require(cxxproc::result<void> result) {
    if (!result) throw std::runtime_error(result.error().message());
}

enum class producer { raw, stream_bulk, stream_records };

double sample(const std::filesystem::path& fixture, std::string_view data,
              producer mode, std::size_t buffer_size, std::size_t records) {
    const auto start = std::chrono::steady_clock::now();
    auto child = require(cxxproc::spawn({
        .program = fixture, .args = {"count"}, .err = cxxproc::redirect::null()
    }));
    if (mode == producer::raw) {
        auto input = child.take_stdin();
        require(input.write_all(data, 10s));
        input.close();
    } else {
        cxxproc::pipe_ostream input{
            child.take_stdin(), {.buffer_size = buffer_size, .io_timeout = 10s}
        };
        input.exceptions(std::ios::badbit | std::ios::failbit);
        if (mode == producer::stream_bulk) {
            input.write(data.data(), static_cast<std::streamsize>(data.size()));
        } else {
            for (std::size_t i = 0; i < records; ++i)
                input << "item=" << i << ",value=" << 123456789 << '\n';
        }
        require(input.finish());
    }
    const auto completed = require(child.communicate({.timeout = 10s}));
    if (!completed.success() || completed.out != std::to_string(data.size()) + '\n')
        throw std::runtime_error("child byte count does not match the input");
    return std::chrono::duration<double, std::milli>(
        std::chrono::steady_clock::now() - start).count();
}

void benchmark(const std::filesystem::path& fixture, std::string_view name,
               std::string_view data, producer mode, std::size_t buffer_size,
               std::size_t records = 0) {
    constexpr int sample_count = 5;
    sample(fixture, data, mode, buffer_size, records); // unreported warm-up
    std::vector<double> elapsed;
    for (int i = 0; i < sample_count; ++i)
        elapsed.push_back(sample(fixture, data, mode, buffer_size, records));
    std::ranges::sort(elapsed);
    const double median = elapsed[sample_count / 2];
    const double throughput = static_cast<double>(data.size()) / (1024 * 1024) / (median / 1000);
    std::cout << name << ',' << data.size() << ',' << sample_count << ','
              << std::fixed << std::setprecision(3) << median << ','
              << elapsed.front() << ',' << elapsed.back() << ',' << throughput << '\n';
}

} // namespace

int main(int argc, char** argv) {
    if (argc != 2) {
        std::cerr << "usage: cxxproc_iostream_bench /absolute/path/to/child_fixture\n";
        return 2;
    }
    try {
        const auto fixture = std::filesystem::absolute(argv[1]);
        const std::string bulk(16 * 1024 * 1024, 'x');
        constexpr std::size_t records = 4096;
        std::string text;
        for (std::size_t i = 0; i < records; ++i)
            text += "item=" + std::to_string(i) + ",value=123456789\n";

        std::cout << "case,bytes,samples,median_ms,min_ms,max_ms,mib_per_second\n";
        benchmark(fixture, "raw_bulk", bulk, producer::raw, 0);
        benchmark(fixture, "ostream_bulk_buffer0", bulk, producer::stream_bulk, 0);
        benchmark(fixture, "ostream_bulk_buffer8192", bulk, producer::stream_bulk, 8192);
        benchmark(fixture, "raw_preformatted_records", text, producer::raw, 0);
        benchmark(fixture, "ostream_records_buffer0", text, producer::stream_records, 0, records);
        benchmark(fixture, "ostream_records_buffer8192", text, producer::stream_records, 8192, records);
        return 0;
    } catch (const std::exception& e) {
        std::cerr << e.what() << '\n';
        return 1;
    }
}
