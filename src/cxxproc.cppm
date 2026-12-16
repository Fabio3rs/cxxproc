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

#ifdef _WIN32
using native_handle_type = void*;
inline constexpr native_handle_type invalid_native_handle = nullptr;
#else
using native_handle_type = int;
inline constexpr native_handle_type invalid_native_handle = -1;
#endif

enum class channel { stdout_stream, stderr_stream };
enum class redirect_kind { inherit, pipe, null, file, stdout_stream, native };

struct redirect {
    redirect_kind kind = redirect_kind::pipe;
    std::filesystem::path path{};
    bool append = false;
    native_handle_type handle = invalid_native_handle;

    static redirect inherit() { return {redirect_kind::inherit, {}, false}; }
    static redirect pipe() { return {redirect_kind::pipe, {}, false}; }
    static redirect null() { return {redirect_kind::null, {}, false}; }
    static redirect file(std::filesystem::path path, bool append = false) {
        return {redirect_kind::file, std::move(path), append};
    }
    // Borrows the source until spawn returns. The child receives a duplicate.
    static redirect from_native(native_handle_type handle) {
        return {.kind = redirect_kind::native, .handle = handle};
    }
    static redirect to_stdout() { return {redirect_kind::stdout_stream, {}, false}; }
};

// A blocking, non-inherited pipe for wiring child standard streams.
class native_pipe {
    native_handle_type read_ = invalid_native_handle;
    native_handle_type write_ = invalid_native_handle;
    native_pipe(native_handle_type reader, native_handle_type writer) noexcept
        : read_(reader), write_(writer) {}
public:
    native_pipe() noexcept = default;
    ~native_pipe();
    native_pipe(native_pipe&&) noexcept;
    native_pipe& operator=(native_pipe&&) noexcept;
    native_pipe(const native_pipe&) = delete;
    native_pipe& operator=(const native_pipe&) = delete;
    static result<native_pipe> create();
    [[nodiscard]] native_handle_type read_handle() const noexcept { return read_; }
    [[nodiscard]] native_handle_type write_handle() const noexcept { return write_; }
    void close_read() noexcept;
    void close_write() noexcept;
};

struct environment {
    bool inherit = true;
    // nullopt removes a variable; an empty string sets an empty value.
    std::vector<std::pair<std::string, std::optional<std::string>>> changes{};
};

enum class group { direct_child, new_group };

#ifdef _WIN32
struct handle_mapping {
    native_handle_type source = invalid_native_handle;
    // Child-only environment variable containing the decimal Win32 HANDLE.
    std::string variable;
};
#else
struct descriptor_mapping {
    native_handle_type source = invalid_native_handle;
    int target = -1; // Child descriptor, at least 3.
};
#endif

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
    group process_group = group::direct_child;
    bool collect_usage = false;
    // Sources are borrowed until spawn returns.
#ifdef _WIN32
    std::vector<handle_mapping> extra_handles{};
#else
    std::vector<descriptor_mapping> extra_descriptors{};
#endif
};

struct which_options {
    std::optional<std::filesystem::path> cwd{};
    environment env{};
    bool search_path = true;
};

// Resolves a candidate using the child's environment and working directory.
// A later spawn can fail or resolve a different file.
result<std::filesystem::path> which(const std::filesystem::path&, const which_options& = {});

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

struct shutdown_options {
    bool close_stdin = true;
    milliseconds grace_period{2000};
    // Additional wait after the cooperative request.
    milliseconds terminate_after{5000};
    bool force = false;
};

struct resource_usage {
    std::optional<std::chrono::microseconds> user_cpu;
    std::optional<std::chrono::microseconds> kernel_cpu;
    std::optional<std::uint64_t> peak_resident_bytes;
    std::optional<std::uint64_t> read_operations;
    std::optional<std::uint64_t> write_operations;
    std::optional<std::uint64_t> read_bytes;
    std::optional<std::uint64_t> write_bytes;
};

struct process_usage {
    resource_usage child;
    // Sampled when the leader's exit is observed, before closing the job.
    std::optional<resource_usage> group;
    std::optional<std::uint32_t> active_group_processes;
    std::chrono::steady_clock::duration elapsed{};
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
    std::optional<process_usage> usage;
    [[nodiscard]] bool success() const noexcept {
        return reason == completion_reason::exited && status.success();
    }
};

namespace detail {
struct pipe_state;
struct process_state;
struct terminal_access;
struct terminal_settings {
    unsigned columns;
    unsigned rows;
    bool raw;
};
}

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
    // Borrowed until close, move, release or destruction. Do not close it.
    [[nodiscard]] native_handle_type native_handle() const noexcept;
    // Transfers ownership and invalidates this endpoint.
    [[nodiscard]] native_handle_type release() noexcept;
    // Takes ownership even on failure. Requires a pipe end of the right
    // direction, overlapped on Windows, with no pending operations.
    static result<pipe_reader> adopt(native_handle_type);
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
    // Borrowed until close, move, release or destruction. Do not close it.
    [[nodiscard]] native_handle_type native_handle() const noexcept;
    // Transfers ownership and invalidates this endpoint.
    [[nodiscard]] native_handle_type release() noexcept;
    // Takes ownership even on failure. Requires a pipe end of the right
    // direction, overlapped on Windows, with no pending operations.
    static result<pipe_writer> adopt(native_handle_type);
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
    friend struct detail::terminal_access;
    static result<process> spawn_impl(const command&, const detail::terminal_settings*);
    result<completion> pump(const io_options&, const shutdown_options*);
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
    // Borrowed process HANDLE on Windows, pidfd (when available and not
    // yet reaped) on Linux. Never close it or reap the child externally.
    [[nodiscard]] native_handle_type native_handle() const noexcept;
    pipe_writer& stdin_pipe() noexcept { return input_; }
    pipe_reader& stdout_pipe() noexcept { return output_; }
    pipe_reader& stderr_pipe() noexcept { return error_; }
    pipe_writer take_stdin() noexcept { return std::move(input_); }
    pipe_reader take_stdout() noexcept { return std::move(output_); }
    pipe_reader take_stderr() noexcept { return std::move(error_); }
    void close_stdin() noexcept { input_.close(); }
    [[nodiscard]] std::optional<process_usage> usage() const noexcept;
    result<std::optional<exit_status>> try_wait();
    // Does not drain pipes. A timeout leaves the child owned and running.
    result<exit_status> wait(std::optional<milliseconds> timeout = {}, std::stop_token stop = {});
    result<void> interrupt();
    result<void> request_exit();
    result<void> terminate();
    // Drains owned outputs without retaining them. On policy timeout with
    // force disabled, returns timed_out and keeps ownership of the child.
    result<completion> shutdown(const shutdown_options& = {});
    // One exclusive I/O pump. Closes stdin after input, drains both outputs,
    // waits/reaps, and returns partial output on timeout/cancellation/I/O error.
    // May throw bad_alloc or the callback's exception, after cleaning up.
    result<completion> communicate(const io_options& = {});
};

// Backend bridge used by the optional cxxproc.pty module.
struct detail::terminal_access {
    static result<process> spawn(const command&, const terminal_settings&);
    static result<void> resize(process&, unsigned columns, unsigned rows);
};

inline result<process> spawn(const command& cmd) { return process::spawn(cmd); }
result<completion> run(const command&, const io_options& = {});

} // namespace cxxproc
