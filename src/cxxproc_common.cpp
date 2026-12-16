module;
#ifndef CXXPROC_IMPORT_STD
#include <algorithm>
#include <chrono>
#include <expected>
#include <span>
#include <stop_token>
#include <system_error>
#endif
module cxxproc;
#ifdef CXXPROC_IMPORT_STD
import std;
#endif

namespace cxxproc {

result<void> pipe_writer::write_all(std::span<const std::byte> bytes,
    std::optional<milliseconds> timeout, std::stop_token stop) {
    using clock = std::chrono::steady_clock;
    if (timeout && timeout->count() < 0)
        return std::unexpected(error{std::make_error_code(std::errc::invalid_argument), "negative write_all timeout"});
    std::optional<clock::time_point> deadline;
    if (timeout) {
        const auto now = clock::now();
        const auto maximum = std::chrono::duration_cast<milliseconds>(clock::time_point::max() - now);
        deadline = *timeout >= maximum ? clock::time_point::max() : now + *timeout;
    }
    bool first_attempt = true;
    while (!bytes.empty()) {
        std::optional<milliseconds> remaining;
        if (deadline) {
            if (!first_attempt && clock::now() >= *deadline)
                return std::unexpected(error{std::make_error_code(std::errc::timed_out), "write_all"});
            remaining = std::max(milliseconds{0},
                std::chrono::ceil<milliseconds>(*deadline - clock::now()));
        }
        auto written = write_some(bytes, remaining, stop);
        first_attempt = false;
        if (!written) return std::unexpected(written.error());
        if (*written == 0)
            return std::unexpected(error{std::make_error_code(std::errc::io_error), "write_all: zero progress"});
        bytes = bytes.subspan(*written);
    }
    return {};
}

result<completion> run(const command& cmd, const io_options& options) {
    auto child = process::spawn(cmd);
    if (!child) return std::unexpected(child.error());
    return child->communicate(options);
}

} // namespace cxxproc
