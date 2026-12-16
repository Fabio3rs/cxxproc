module;
#ifndef CXXPROC_IMPORT_STD
#include <algorithm>
#include <chrono>
#include <expected>
#include <span>
#include <stop_token>
#include <system_error>
#include <utility>
#endif
module cxxproc;
#ifdef CXXPROC_IMPORT_STD
import std;
#endif

namespace cxxproc {

native_pipe::~native_pipe() {
    close_read();
    close_write();
}

native_pipe::native_pipe(native_pipe&& other) noexcept
    : read_(std::exchange(other.read_, invalid_native_handle)),
      write_(std::exchange(other.write_, invalid_native_handle)) {}

native_pipe& native_pipe::operator=(native_pipe&& other) noexcept {
    if (this != &other) {
        close_read();
        close_write();
        read_ = std::exchange(other.read_, invalid_native_handle);
        write_ = std::exchange(other.write_, invalid_native_handle);
    }
    return *this;
}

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

result<process> process::spawn(const command& cmd) {
    return spawn_impl(cmd, nullptr);
}

result<process> detail::terminal_access::spawn(const command& cmd, const terminal_settings& settings) {
    if (settings.columns == 0 || settings.rows == 0 || settings.columns > 32767 || settings.rows > 32767 ||
        cmd.in.kind != redirect_kind::pipe || cmd.out.kind != redirect_kind::pipe ||
        cmd.err.kind != redirect_kind::pipe)
        return std::unexpected(error{std::make_error_code(std::errc::invalid_argument), "terminal options"});
    return process::spawn_impl(cmd, &settings);
}

result<completion> process::communicate(const io_options& options) {
    auto completion = pump(options, nullptr);
    if (completion) completion->usage = usage();
    return completion;
}

result<completion> process::shutdown(const shutdown_options& options) {
    if (options.grace_period.count() < 0 || options.terminate_after.count() < 0)
        return std::unexpected(error{std::make_error_code(std::errc::invalid_argument), "shutdown durations"});
    auto completion = pump({.capture_stdout = false, .capture_stderr = false}, &options);
    if (completion) completion->usage = usage();
    return completion;
}

result<completion> run(const command& cmd, const io_options& options) {
    auto child = process::spawn(cmd);
    if (!child) return std::unexpected(child.error());
    return child->communicate(options);
}

} // namespace cxxproc
