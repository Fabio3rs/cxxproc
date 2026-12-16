module;
#ifndef CXXPROC_IMPORT_STD
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <expected>
#include <filesystem>
#include <functional>
#include <memory>
#include <optional>
#include <span>
#include <stop_token>
#include <string>
#include <string_view>
#include <system_error>
#include <utility>
#include <vector>
#endif

export module cxxproc;
#ifdef CXXPROC_IMPORT_STD
import std;
#endif

export namespace cxxproc {

struct error {
    std::error_code code;
    std::string operation;
    [[nodiscard]] std::string message() const {
        return operation + ": " + code.message();
    }
};

template<class T> using result = std::expected<T, error>;
using milliseconds = std::chrono::milliseconds;

enum class channel { stdout_stream, stderr_stream };
enum class redirect_kind { inherit, pipe, null, file, stdout_stream };

struct redirect {
    redirect_kind kind = redirect_kind::pipe;
    std::filesystem::path path{};
    bool append = false;

    static redirect inherit() { return {redirect_kind::inherit, {}, false}; }
    static redirect pipe() { return {redirect_kind::pipe, {}, false}; }
    static redirect null() { return {redirect_kind::null, {}, false}; }
    static redirect file(std::filesystem::path path, bool append = false) {
        return {redirect_kind::file, std::move(path), append};
    }
    static redirect to_stdout() { return {redirect_kind::stdout_stream, {}, false}; }
};

struct environment {
    bool inherit = true;
    // nullopt removes a variable; an empty string sets an empty value.
    std::vector<std::pair<std::string, std::optional<std::string>>> changes{};
};

struct command {
    std::filesystem::path program{};
    // Excludes argv[0]. No shell interpretation. Windows strings are UTF-8.
    std::vector<std::string> args{};
    std::optional<std::filesystem::path> cwd{};
    environment env{};
    redirect in = redirect::pipe();
    redirect out = redirect::pipe();
    redirect err = redirect::pipe();
    // Search the effective child PATH. Paths containing a directory component
    // are resolved against cwd, or against the current directory if absent.
    bool search_path = true;
};

struct exit_status {
    std::uint32_t code = 0;
    int signal = 0;
    [[nodiscard]] bool success() const noexcept { return code == 0 && signal == 0; }
};

enum class completion_reason {
    exited, timed_out, cancelled, capture_limit, io_error, drain_timeout
};
enum class overflow_policy { truncate, terminate };

struct io_options {
    // Binary-safe, borrowed until communicate/run returns.
    std::string_view input{};
    // Measured from entering communicate(), excluding spawn.
    std::optional<milliseconds> timeout{};
    std::stop_token stop{};
    // An escaped descendant can retain a pipe after the direct child exits.
    milliseconds post_exit_drain_timeout{250};
    std::size_t buffer_size = 64 * 1024;
    bool capture_stdout = true;
    bool capture_stderr = true;
    // Limit PER stream; exceeding it continues draining by default.
    std::size_t max_capture_bytes = 8 * 1024 * 1024;
    overflow_policy overflow = overflow_policy::truncate;
    // Runs on the caller's thread, one borrowed chunk at a time. Must not block
    // indefinitely or reenter this process. Exceptions trigger child cleanup.
    std::function<void(channel, std::span<const std::byte>)> on_output{};
};

struct completion {
    exit_status status;
    completion_reason reason = completion_reason::exited;
    std::string out;
    std::string err;
    std::uint64_t stdout_bytes = 0;
    std::uint64_t stderr_bytes = 0;
    std::uint64_t input_bytes = 0;
    bool stdout_truncated = false;
    bool stderr_truncated = false;
    bool stdin_closed_early = false;
    bool output_incomplete = false;
    std::optional<error> failure;
    [[nodiscard]] bool success() const noexcept {
        return reason == completion_reason::exited && status.success();
    }
};

namespace detail { struct pipe_state; struct process_state; }

class pipe_reader {
    std::unique_ptr<detail::pipe_state> state_;
    explicit pipe_reader(std::unique_ptr<detail::pipe_state>);
    friend class process;
public:
    pipe_reader() noexcept;
    ~pipe_reader();
    pipe_reader(pipe_reader&&) noexcept;
    pipe_reader& operator=(pipe_reader&&) noexcept;
    pipe_reader(const pipe_reader&) = delete;
    pipe_reader& operator=(const pipe_reader&) = delete;
    [[nodiscard]] bool valid() const noexcept;
    void close() noexcept;
    // Zero means EOF (or an empty caller buffer). Errors never masquerade as EOF.
    result<std::size_t> read_some(std::span<std::byte>,
        std::optional<milliseconds> timeout = {}, std::stop_token stop = {});
};

class pipe_writer {
    std::unique_ptr<detail::pipe_state> state_;
    explicit pipe_writer(std::unique_ptr<detail::pipe_state>);
    friend class process;
public:
    pipe_writer() noexcept;
    ~pipe_writer();
    pipe_writer(pipe_writer&&) noexcept;
    pipe_writer& operator=(pipe_writer&&) noexcept;
    pipe_writer(const pipe_writer&) = delete;
    pipe_writer& operator=(const pipe_writer&) = delete;
    [[nodiscard]] bool valid() const noexcept;
    void close() noexcept;
    result<std::size_t> write_some(std::span<const std::byte>,
        std::optional<milliseconds> timeout = {}, std::stop_token stop = {});
    // Timeout applies to the whole operation. Prefer write_some when partial
    // progress must remain available after an error.
    result<void> write_all(std::span<const std::byte>,
        std::optional<milliseconds> timeout = {}, std::stop_token stop = {});
    result<void> write_all(std::string_view text,
        std::optional<milliseconds> timeout = {}, std::stop_token stop = {}) {
        return write_all(std::as_bytes(std::span{text.data(), text.size()}), timeout, stop);
    }
};

class process {
    std::unique_ptr<detail::process_state> state_;
    pipe_writer input_;
    pipe_reader output_;
    pipe_reader error_;
    process() noexcept;
public:
    // Owned child: destruction kills and reaps the direct child if necessary.
    // Destruction can block for OS cleanup. There is deliberately no detach().
    ~process();
    process(process&&) noexcept;
    process& operator=(process&&) noexcept;
    process(const process&) = delete;
    process& operator=(const process&) = delete;
    static result<process> spawn(const command&);
    [[nodiscard]] bool valid() const noexcept;
    [[nodiscard]] std::uint64_t id() const noexcept;
    pipe_writer& stdin_pipe() noexcept { return input_; }
    pipe_reader& stdout_pipe() noexcept { return output_; }
    pipe_reader& stderr_pipe() noexcept { return error_; }
    pipe_writer take_stdin() noexcept { return std::move(input_); }
    pipe_reader take_stdout() noexcept { return std::move(output_); }
    pipe_reader take_stderr() noexcept { return std::move(error_); }
    void close_stdin() noexcept { input_.close(); }
    result<std::optional<exit_status>> try_wait();
    // Does not drain pipes. A timeout leaves the child owned and running.
    result<exit_status> wait(std::optional<milliseconds> timeout = {}, std::stop_token stop = {});
    result<void> terminate();
    // One exclusive I/O pump. Closes stdin after input, drains both outputs,
    // waits/reaps, and returns partial output on timeout/cancellation/I/O error.
    // May throw bad_alloc or the callback's exception, after cleaning up.
    result<completion> communicate(const io_options& = {});
};

inline result<process> spawn(const command& cmd) { return process::spawn(cmd); }
result<completion> run(const command&, const io_options& = {});

} // namespace cxxproc
