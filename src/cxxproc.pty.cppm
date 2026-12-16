module;
#ifndef CXXPROC_IMPORT_STD
#include <expected>
#include <optional>
#include <span>
#include <stop_token>
#include <system_error>
#include <utility>
#endif

export module cxxproc.pty;
#ifdef CXXPROC_IMPORT_STD
import std;
#endif
export import cxxproc;

export namespace cxxproc {

struct pty_options {
    unsigned columns = 80;
    unsigned rows = 24;
    bool raw = false; // Linux only. ConPTY mode is controlled by the child.
};

// Owns a child attached to a terminal. Input and merged output are terminal
// data and can be subject to echo, line discipline, and VT encoding.
class terminal {
    process child_;
    explicit terminal(process child) noexcept : child_(std::move(child)) {}
    friend result<terminal> spawn_pty(const command&, const pty_options&);
public:
    terminal(terminal&&) noexcept = default;
    terminal& operator=(terminal&&) noexcept = default;

    result<std::size_t> read_some(std::span<std::byte> bytes,
        std::optional<milliseconds> timeout = {}, std::stop_token stop = {}) {
        return child_.stdout_pipe().read_some(bytes, timeout, stop);
    }

    result<void> write_all(std::span<const std::byte> bytes,
        std::optional<milliseconds> timeout = {}, std::stop_token stop = {}) {
        return child_.stdin_pipe().write_all(bytes, timeout, stop);
    }

    result<void> write_all(std::string_view text,
        std::optional<milliseconds> timeout = {}, std::stop_token stop = {}) {
        return child_.stdin_pipe().write_all(text, timeout, stop);
    }

    result<void> resize(unsigned columns, unsigned rows) {
        if (!child_.valid() || !columns || !rows || columns > 32767 || rows > 32767)
            return std::unexpected(error{std::make_error_code(std::errc::invalid_argument), "terminal size"});
        return detail::terminal_access::resize(child_, columns, rows);
    }

    result<exit_status> wait(std::optional<milliseconds> timeout = {}, std::stop_token stop = {}) {
        return child_.wait(timeout, stop);
    }

    result<void> terminate() { return child_.terminate(); }
};

inline result<terminal> spawn_pty(const command& cmd, const pty_options& options = {}) {
    auto child = detail::terminal_access::spawn(cmd, {options.columns, options.rows, options.raw});
    if (!child) return std::unexpected(std::move(child.error()));
    return terminal(std::move(*child));
}

} // namespace cxxproc
