module;
#ifndef _GNU_SOURCE
#define _GNU_SOURCE
#endif
#ifndef CXXPROC_IMPORT_STD
#include <algorithm>
#include <array>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <expected>
#include <filesystem>
#include <functional>
#include <limits>
#include <map>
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
#include <errno.h>
#include <limits.h>
#include <fcntl.h>
#include <poll.h>
#include <pthread.h>
#include <signal.h>
#include <spawn.h>
#include <sys/eventfd.h>
#include <sys/ioctl.h>
#include <sys/resource.h>
#include <sys/stat.h>
#include <sys/syscall.h>
#include <sys/types.h>
#include <sys/wait.h>
#include <unistd.h>
#include <stdlib.h>
#include <termios.h>

module cxxproc;
#ifdef CXXPROC_IMPORT_STD
import std;
#endif

namespace cxxproc::detail {

using clock = std::chrono::steady_clock;
using deadline = std::optional<clock::time_point>;

error native_error(std::string operation, int code = errno) {
    return {{code, std::generic_category()}, std::move(operation)};
}

error invalid(std::string operation) {
    return {std::make_error_code(std::errc::invalid_argument), std::move(operation)};
}

struct unique_fd {
    int value = -1;
    unique_fd() noexcept = default;
    explicit unique_fd(int fd) noexcept : value(fd) {}
    ~unique_fd() { reset(); }
    unique_fd(unique_fd&& other) noexcept : value(std::exchange(other.value, -1)) {}
    unique_fd& operator=(unique_fd&& other) noexcept {
        if (this != &other) { reset(); value = std::exchange(other.value, -1); }
        return *this;
    }
    unique_fd(const unique_fd&) = delete;
    unique_fd& operator=(const unique_fd&) = delete;
    void reset() noexcept {
        // Linux releases the descriptor even on EINTR. Never retry close().
        if (const int fd = std::exchange(value, -1); fd >= 0) ::close(fd);
    }
};

result<unique_fd> above_stdio(unique_fd fd) {
    if (fd.value >= 3) return fd;
    const int copy = ::fcntl(fd.value, F_DUPFD_CLOEXEC, 3);
    if (copy < 0) return std::unexpected(native_error("fcntl(F_DUPFD_CLOEXEC)"));
    return unique_fd(copy);
}

struct pipe_state {
    unique_fd handle;
    bool eof = false;
    bool terminal = false;
    explicit pipe_state(unique_fd fd) noexcept : handle(std::move(fd)) {}
};

result<std::unique_ptr<pipe_state>> adopt_pipe(unique_fd fd, int direction) {
    const int flags = ::fcntl(fd.value, F_GETFL);
    if (flags < 0) return std::unexpected(native_error("fcntl(F_GETFL)"));
    struct stat info{};
    if (::fstat(fd.value, &info) < 0)
        return std::unexpected(native_error("fstat(adopt pipe)"));
    if (!S_ISFIFO(info.st_mode) || (flags & O_ACCMODE) != direction)
        return std::unexpected(invalid("adopt pipe type or direction"));
    if (::fcntl(fd.value, F_SETFD, FD_CLOEXEC) < 0)
        return std::unexpected(native_error("fcntl(F_SETFD)"));
    if (::fcntl(fd.value, F_SETFL, flags | O_NONBLOCK) < 0)
        return std::unexpected(native_error("fcntl(F_SETFL)"));
    return std::make_unique<pipe_state>(std::move(fd));
}

exit_status decode_status(int status) noexcept {
    if (WIFEXITED(status)) return {static_cast<std::uint32_t>(WEXITSTATUS(status)), 0};
    if (WIFSIGNALED(status)) return {0, WTERMSIG(status)};
    return {};
}

struct process_state {
    pid_t pid = -1;
    unique_fd pidfd;
    std::optional<exit_status> status;
    bool grouped = false;
    std::optional<clock::time_point> usage_start;
    std::optional<process_usage> usage;

    void record_usage(const rusage& native) noexcept {
        using namespace std::chrono;
        resource_usage child{
            .user_cpu = seconds(native.ru_utime.tv_sec) + microseconds(native.ru_utime.tv_usec),
            .kernel_cpu = seconds(native.ru_stime.tv_sec) + microseconds(native.ru_stime.tv_usec),
            .peak_resident_bytes = static_cast<std::uint64_t>(native.ru_maxrss) * 1024,
            .read_operations = static_cast<std::uint64_t>(native.ru_inblock),
            .write_operations = static_cast<std::uint64_t>(native.ru_oublock),
            .read_bytes = {}, .write_bytes = {}
        };
        usage = process_usage{.child = child, .group = {}, .active_group_processes = {},
                              .elapsed = clock::now() - *usage_start};
    }

    int observe_exit(siginfo_t& info) const noexcept {
        int rc;
        do { rc = ::waitid(P_PID, static_cast<id_t>(pid), &info, WEXITED | WNOHANG | WNOWAIT); }
        while (rc < 0 && errno == EINTR);
        return rc < 0 ? errno : 0;
    }

    int signal_group(int signal) const noexcept {
        if (!grouped || status || pid <= 1) return 0;
        if (pid == ::getpgrp()) return EPERM;
        if (::kill(-pid, signal) == 0 || errno == ESRCH) return 0;
        return errno;
    }

    int signal_owned(int signal) noexcept {
        if (grouped && !status) {
            siginfo_t info{};
            if (const int rc = observe_exit(info)) return rc;
        }
        const int group_error = signal_group(signal);
        const int child_error = !grouped || ::getpgid(pid) != pid || group_error
            ? send_signal(signal) : 0;
        return group_error ? group_error : child_error;
    }

    int send_signal(int signal) noexcept {
        if (pid <= 0 || status) return 0;
#ifdef SYS_pidfd_send_signal
        if (pidfd.value >= 0) {
            if (::syscall(SYS_pidfd_send_signal, pidfd.value, signal, nullptr, 0) == 0)
                return 0;
            if (errno != ENOSYS) return errno == ESRCH ? 0 : errno;
        }
#endif
        if (::kill(pid, signal) == 0 || errno == ESRCH) return 0;
        return errno;
    }

    void cleanup() noexcept {
        if (pid <= 0 || status) return;
        // An external SIGCHLD handler must not reap children owned by this lib.
        // A failed kill must not turn a destructor into an infinite wait.
        if (grouped) {
            siginfo_t info{};
            if (observe_exit(info) != 0) return;
            signal_group(SIGKILL);
        }
        const int kill_error = send_signal(SIGKILL);
        int native_status = 0;
        pid_t waited;
        do { waited = ::waitpid(pid, &native_status, kill_error ? WNOHANG : 0); }
        while (waited < 0 && errno == EINTR);
        if (waited == pid) status = decode_status(native_status);
    }
    ~process_state() { cleanup(); }
};

deadline after(std::optional<milliseconds> timeout) {
    if (!timeout) return {};
    const auto now = clock::now();
    const auto remaining = std::chrono::duration_cast<milliseconds>(clock::time_point::max() - now);
    if (*timeout >= remaining) return clock::time_point::max();
    return now + *timeout;
}

int timeout_ms(deadline until, int maximum = INT_MAX) {
    if (!until) return maximum == INT_MAX ? -1 : maximum;
    const auto remaining = *until - clock::now();
    if (remaining <= clock::duration::zero()) return 0;
    const auto rounded = std::chrono::ceil<milliseconds>(remaining).count();
    return static_cast<int>(std::min<std::int64_t>(rounded, maximum));
}

struct stop_wakeup {
    int fd;
    void operator()() const noexcept {
        const std::uint64_t value = 1;
        ssize_t n;
        do { n = ::write(fd, &value, sizeof(value)); } while (n < 0 && errno == EINTR);
        // EAGAIN is already a pending wakeup. eventfd has no SIGPIPE behavior.
    }
};

struct stop_registration {
    unique_fd fd;
    // Destroy callback before descriptor: callback may execute on another thread.
    std::optional<std::stop_callback<stop_wakeup>> callback;
    result<void> attach(std::stop_token token) {
        if (!token.stop_possible()) return {};
        const int raw = ::eventfd(0, EFD_CLOEXEC | EFD_NONBLOCK);
        if (raw < 0) return std::unexpected(native_error("eventfd"));
        auto elevated = above_stdio(unique_fd(raw));
        if (!elevated) return std::unexpected(elevated.error());
        fd = std::move(*elevated);
        callback.emplace(token, stop_wakeup{fd.value});
        return {};
    }
};

result<void> wait_ready(int fd, short events, deadline until,
                        std::stop_token stop, stop_registration& cancel) {
    for (;;) {
        if (stop.stop_requested())
            return std::unexpected(error{std::make_error_code(std::errc::operation_canceled), "pipe I/O"});
        std::array<pollfd, 2> fds{{{fd, events, 0}, {cancel.fd.value, POLLIN, 0}}};
        const int n = ::poll(fds.data(), fds.size(), timeout_ms(until));
        if (n < 0) {
            if (errno == EINTR) continue;
            return std::unexpected(native_error("poll"));
        }
        if (stop.stop_requested())
            return std::unexpected(error{std::make_error_code(std::errc::operation_canceled), "pipe I/O"});
        if (n == 0) {
            if (until && clock::now() >= *until)
                return std::unexpected(error{std::make_error_code(std::errc::timed_out), "pipe I/O"});
            continue;
        }
        if (fds[0].revents & POLLNVAL)
            return std::unexpected(native_error("poll invalid descriptor", EBADF));
        if (fds[0].revents) return {}; // HUP still requires a final read.
    }
}

// Suppress only this write's SIGPIPE, retaining an already pending signal and
// restoring the calling thread's mask. Never change process-wide disposition.
ssize_t write_without_sigpipe(int fd, const void* data, std::size_t size) noexcept {
    sigset_t blocked, old_mask, pending;
    ::sigemptyset(&blocked);
    ::sigaddset(&blocked, SIGPIPE);
    const int mask_error = ::pthread_sigmask(SIG_BLOCK, &blocked, &old_mask);
    if (mask_error != 0) { errno = mask_error; return -1; }
    if (::sigpending(&pending) != 0) {
        const int saved = errno;
        ::pthread_sigmask(SIG_SETMASK, &old_mask, nullptr);
        errno = saved;
        return -1;
    }
    const bool already_pending = ::sigismember(&pending, SIGPIPE) == 1;
    const ssize_t n = ::write(fd, data, size);
    const int saved = errno;
    if (n < 0 && saved == EPIPE && !already_pending) {
        const timespec zero{};
        while (::sigtimedwait(&blocked, nullptr, &zero) < 0 && errno == EINTR) {}
    }
    ::pthread_sigmask(SIG_SETMASK, &old_mask, nullptr);
    errno = saved;
    return n;
}

bool has_nul(std::string_view s) { return s.find('\0') != std::string_view::npos; }

result<void> validate(const command& cmd) {
    if (cmd.program.empty() || has_nul(cmd.program.native()))
        return std::unexpected(invalid("program must be nonempty and contain no NUL"));
    if (cmd.cwd && (cmd.cwd->empty() || has_nul(cmd.cwd->native())))
        return std::unexpected(invalid("cwd must be nonempty and contain no NUL"));
    for (const auto& arg : cmd.args)
        if (has_nul(arg)) return std::unexpected(invalid("argument contains NUL"));
    for (const auto& [key, value] : cmd.env.changes) {
        if (key.empty() || key.find('=') != std::string::npos || has_nul(key))
            return std::unexpected(invalid("environment variable name"));
        if (value && has_nul(*value))
            return std::unexpected(invalid("environment variable value contains NUL"));
    }
    const std::array<const redirect*, 3> redirects{&cmd.in, &cmd.out, &cmd.err};
    for (std::size_t i = 0; i < redirects.size(); ++i) {
        const auto& r = *redirects[i];
        if (r.kind == redirect_kind::stdout_stream && i != 2)
            return std::unexpected(invalid("to_stdout is valid only for stderr"));
        if (r.kind == redirect_kind::file && (r.path.empty() || has_nul(r.path.native())))
            return std::unexpected(invalid("redirect file path"));
    }
    return {};
}

using environment_map = std::map<std::string, std::string, std::less<>>;

environment_map effective_environment(const environment& env) {
    environment_map values;
    if (env.inherit) {
        // Applications must synchronize concurrent changes to the global env.
        for (char** p = ::environ; p && *p; ++p) {
            const std::string_view entry(*p);
            const auto equal = entry.find('=');
            if (equal != std::string_view::npos && equal != 0)
                values.insert_or_assign(std::string(entry.substr(0, equal)), std::string(entry.substr(equal + 1)));
        }
    }
    for (const auto& [key, value] : env.changes) {
        if (value) values.insert_or_assign(key, *value);
        else values.erase(key);
    }
    return values;
}

result<std::filesystem::path> working_directory(const command& cmd) {
    if (cmd.cwd && cmd.cwd->is_absolute()) return *cmd.cwd;
    std::error_code ec;
    auto base = std::filesystem::current_path(ec);
    if (ec) return std::unexpected(error{ec, "current_path"});
    if (cmd.cwd) base = cmd.cwd->is_absolute() ? *cmd.cwd : base / *cmd.cwd;
    // Do not lexically normalize: symlink/../ has filesystem semantics.
    return base;
}

int executable_access(const std::filesystem::path& path) {
    struct stat st{};
    if (::stat(path.c_str(), &st) < 0) return errno;
    if (!S_ISREG(st.st_mode)) return EACCES;
    return ::faccessat(AT_FDCWD, path.c_str(), X_OK, AT_EACCESS) == 0 ? 0 : errno;
}

result<std::filesystem::path> resolve_program(const command& cmd,
        const std::filesystem::path& cwd, const environment_map& env, bool verify_explicit = false) {
    if (cmd.program.is_absolute() || cmd.program.has_parent_path() || !cmd.search_path) {
        auto candidate = cmd.program.is_absolute() ? cmd.program : cwd / cmd.program;
        if (verify_explicit) {
            if (const int rc = executable_access(candidate))
                return std::unexpected(native_error("resolve explicit executable", rc));
        }
        return candidate;
    }
    const auto entry = env.find("PATH");
    if (entry == env.end())
        return std::unexpected(native_error("PATH is absent from child environment", ENOENT));
    std::string_view path(entry->second);
    bool denied = false;
    for (;;) {
        const auto split = path.find(':');
        const auto dir = path.substr(0, split);
        std::filesystem::path candidate = dir.empty() ? cwd : std::filesystem::path(dir);
        if (!candidate.is_absolute()) candidate = cwd / candidate;
        candidate /= cmd.program;
        const int rc = executable_access(candidate);
        if (!rc) return candidate;
        if (rc == EACCES || rc == EPERM) denied = true;
        else if (rc != ENOENT && rc != ENOTDIR)
            return std::unexpected(native_error("resolve executable", rc));
        if (split == std::string_view::npos) break;
        path.remove_prefix(split + 1);
    }
    return std::unexpected(native_error("resolve executable in child PATH", denied ? EACCES : ENOENT));
}

struct spawn_attributes {
    posix_spawnattr_t value{};
    int init_error = ::posix_spawnattr_init(&value);
    ~spawn_attributes() { if (!init_error) ::posix_spawnattr_destroy(&value); }
};

int resize_terminal(int fd, unsigned columns, unsigned rows) {
    winsize size{};
    size.ws_col = static_cast<unsigned short>(columns);
    size.ws_row = static_cast<unsigned short>(rows);
    return ::ioctl(fd, TIOCSWINSZ, &size);
}

struct file_actions {
    posix_spawn_file_actions_t value{};
    int init_error = ::posix_spawn_file_actions_init(&value);
    ~file_actions() { if (!init_error) ::posix_spawn_file_actions_destroy(&value); }
};

result<std::array<unique_fd, 2>> blocking_pipe() {
    int raw[2];
    if (::pipe2(raw, O_CLOEXEC) != 0) return std::unexpected(native_error("pipe2"));
    unique_fd read_end(raw[0]), write_end(raw[1]);
    auto reader = above_stdio(std::move(read_end));
    if (!reader) return std::unexpected(std::move(reader.error()));
    auto writer = above_stdio(std::move(write_end));
    if (!writer) return std::unexpected(std::move(writer.error()));
    return std::array{std::move(*reader), std::move(*writer)};
}

struct staged_descriptor {
    unique_fd source;
    int target;
};

result<std::vector<staged_descriptor>> stage_descriptors(const command& cmd) {
    auto mappings = cmd.extra_descriptors;
    std::ranges::sort(mappings, {}, &descriptor_mapping::target);
    int last = 2;
    for (const auto& mapping : mappings) {
        if (mapping.target <= last || mapping.target == INT_MAX)
            return std::unexpected(invalid("duplicate or invalid child descriptor"));
        if (::fcntl(mapping.source, F_GETFD) < 0)
            return std::unexpected(native_error("validate mapped descriptor"));
        last = mapping.target;
    }
    std::vector<staged_descriptor> staged;
    staged.reserve(mappings.size());
    for (const auto& mapping : mappings) {
        const int copy = ::fcntl(mapping.source, F_DUPFD_CLOEXEC, last + 1);
        if (copy < 0) return std::unexpected(native_error("stage mapped descriptor"));
        staged.push_back({unique_fd(copy), mapping.target});
    }
    return staged;
}

int map_descriptors(file_actions& actions, std::span<const staged_descriptor> staged) {
    // Close every gap independent of what the parent's descriptor table
    // contained when spawn began. The staged sources sit above every target.
    int next = 3;
    for (const auto& entry : staged) {
        while (next < entry.target) {
            if (const int rc = ::posix_spawn_file_actions_addclose(&actions.value, next++))
                return rc;
        }
        if (const int rc = ::posix_spawn_file_actions_adddup2(&actions.value, entry.source.value, entry.target))
            return rc;
        next = entry.target + 1;
    }
    return ::posix_spawn_file_actions_addclosefrom_np(&actions.value, next);
}

struct redirection {
    unique_fd child;
    std::unique_ptr<pipe_state> parent;
};

result<redirection> prepare_redirect(const redirect& r, int target,
                                    const std::filesystem::path& cwd) {
    redirection result;
    if (r.kind == redirect_kind::stdout_stream) return result;
    if (r.kind == redirect_kind::inherit) {
        const int copy = ::fcntl(target, F_DUPFD_CLOEXEC, 3);
        if (copy < 0) {
            if (errno == EBADF) return result; // Keep a closed standard stream closed.
            return std::unexpected(native_error("duplicate inherited standard stream"));
        }
        result.child = unique_fd(copy);
        return result;
    }
    if (r.kind == redirect_kind::native) {
        const int copy = ::fcntl(r.handle, F_DUPFD_CLOEXEC, 3);
        if (copy < 0) return std::unexpected(native_error("duplicate native standard stream"));
        result.child = unique_fd(copy);
        return result;
    }
    if (r.kind == redirect_kind::pipe) {
        auto ends = blocking_pipe();
        if (!ends) return std::unexpected(std::move(ends.error()));
        const bool input = target == STDIN_FILENO;
        unique_fd parent = std::move((*ends)[input ? 1 : 0]);
        result.child = std::move((*ends)[input ? 0 : 1]);
        const int flags = ::fcntl(parent.value, F_GETFL);
        if (flags < 0 || ::fcntl(parent.value, F_SETFL, flags | O_NONBLOCK) < 0)
            return std::unexpected(native_error("fcntl(O_NONBLOCK)"));
        result.parent = std::make_unique<pipe_state>(std::move(parent));
        return result;
    }
    auto path = r.kind == redirect_kind::null ? std::filesystem::path("/dev/null") : r.path;
    if (!path.is_absolute()) path = cwd / path;
    int flags = O_CLOEXEC;
    if (target == STDIN_FILENO) flags |= O_RDONLY;
    else if (r.kind == redirect_kind::null) flags |= O_WRONLY;
    else flags |= O_WRONLY | O_CREAT | (r.append ? O_APPEND : O_TRUNC);
    const int raw = ::open(path.c_str(), flags, 0666);
    if (raw < 0) return std::unexpected(native_error("open redirect file"));
    auto high = above_stdio(unique_fd(raw));
    if (!high) return std::unexpected(high.error());
    result.child = std::move(*high);
    return result;
}

} // namespace cxxproc::detail

namespace cxxproc {

pipe_reader::pipe_reader() noexcept = default;
pipe_reader::pipe_reader(std::unique_ptr<detail::pipe_state> state) : state_(std::move(state)) {}
pipe_reader::~pipe_reader() = default;
pipe_reader::pipe_reader(pipe_reader&&) noexcept = default;
pipe_reader& pipe_reader::operator=(pipe_reader&&) noexcept = default;
bool pipe_reader::valid() const noexcept { return state_ && state_->handle.value >= 0; }
native_handle_type pipe_reader::native_handle() const noexcept {
    return valid() ? state_->handle.value : invalid_native_handle;
}
native_handle_type pipe_reader::release() noexcept {
    if (!valid()) return invalid_native_handle;
    const auto handle = std::exchange(state_->handle.value, -1);
    state_.reset();
    return handle;
}
result<pipe_reader> pipe_reader::adopt(native_handle_type handle) {
    auto state = detail::adopt_pipe(detail::unique_fd(handle), O_RDONLY);
    if (!state) return std::unexpected(std::move(state.error()));
    return pipe_reader(std::move(*state));
}
void pipe_reader::close() noexcept { state_.reset(); }

result<std::size_t> pipe_reader::read_some(std::span<std::byte> buffer,
        std::optional<milliseconds> timeout, std::stop_token stop) {
    if (timeout && timeout->count() < 0)
        return std::unexpected(detail::invalid("negative pipe timeout"));
    if (buffer.empty()) return 0;
    if (state_ && state_->eof) return 0;
    if (!valid()) return std::unexpected(detail::native_error("read closed pipe", EBADF));
    const auto until = detail::after(timeout);
    detail::stop_registration cancel;
    auto attached = cancel.attach(stop);
    if (!attached) return std::unexpected(attached.error());
    for (;;) {
        if (stop.stop_requested())
            return std::unexpected(error{std::make_error_code(std::errc::operation_canceled), "read pipe"});
        const auto amount = std::min(buffer.size(), static_cast<std::size_t>(SSIZE_MAX));
        const auto n = ::read(state_->handle.value, buffer.data(), amount);
        if (n > 0) return static_cast<std::size_t>(n);
        if (n == 0 || (n < 0 && state_->terminal && errno == EIO)) {
            state_->eof = true;
            state_->handle.reset();
            return 0;
        }
        if (errno == EINTR) {
            if (until && detail::clock::now() >= *until)
                return std::unexpected(error{std::make_error_code(std::errc::timed_out), "read pipe"});
            continue;
        }
        if (errno != EAGAIN && errno != EWOULDBLOCK)
            return std::unexpected(detail::native_error("read pipe"));
        auto ready = detail::wait_ready(state_->handle.value, POLLIN, until, stop, cancel);
        if (!ready) return std::unexpected(ready.error());
    }
}

pipe_writer::pipe_writer() noexcept = default;
pipe_writer::pipe_writer(std::unique_ptr<detail::pipe_state> state) : state_(std::move(state)) {}
pipe_writer::~pipe_writer() = default;
pipe_writer::pipe_writer(pipe_writer&&) noexcept = default;
pipe_writer& pipe_writer::operator=(pipe_writer&&) noexcept = default;
bool pipe_writer::valid() const noexcept { return state_ && state_->handle.value >= 0; }
native_handle_type pipe_writer::native_handle() const noexcept {
    return valid() ? state_->handle.value : invalid_native_handle;
}
native_handle_type pipe_writer::release() noexcept {
    if (!valid()) return invalid_native_handle;
    const auto handle = std::exchange(state_->handle.value, -1);
    state_.reset();
    return handle;
}
result<pipe_writer> pipe_writer::adopt(native_handle_type handle) {
    auto state = detail::adopt_pipe(detail::unique_fd(handle), O_WRONLY);
    if (!state) return std::unexpected(std::move(state.error()));
    return pipe_writer(std::move(*state));
}
void pipe_writer::close() noexcept { state_.reset(); }

result<std::size_t> pipe_writer::write_some(std::span<const std::byte> buffer,
        std::optional<milliseconds> timeout, std::stop_token stop) {
    if (timeout && timeout->count() < 0)
        return std::unexpected(detail::invalid("negative pipe timeout"));
    if (buffer.empty()) return 0;
    if (!valid()) return std::unexpected(detail::native_error("write closed pipe", EBADF));
    const auto until = detail::after(timeout);
    detail::stop_registration cancel;
    auto attached = cancel.attach(stop);
    if (!attached) return std::unexpected(attached.error());
    for (;;) {
        if (stop.stop_requested())
            return std::unexpected(error{std::make_error_code(std::errc::operation_canceled), "write pipe"});
        const auto amount = std::min(buffer.size(), static_cast<std::size_t>(SSIZE_MAX));
        const auto n = detail::write_without_sigpipe(state_->handle.value, buffer.data(), amount);
        if (n >= 0) return static_cast<std::size_t>(n);
        if (errno == EINTR) {
            if (until && detail::clock::now() >= *until)
                return std::unexpected(error{std::make_error_code(std::errc::timed_out), "write pipe"});
            continue;
        }
        if (errno != EAGAIN && errno != EWOULDBLOCK)
            return std::unexpected(detail::native_error("write pipe"));
        auto ready = detail::wait_ready(state_->handle.value, POLLOUT, until, stop, cancel);
        if (!ready) return std::unexpected(ready.error());
    }
}

process::process() noexcept = default;
process::~process() {
    input_.close(); output_.close(); error_.close();
    state_.reset();
}
process::process(process&&) noexcept = default;
process& process::operator=(process&& other) noexcept {
    if (this != &other) {
        input_.close(); output_.close(); error_.close();
        state_ = std::move(other.state_);
        input_ = std::move(other.input_);
        output_ = std::move(other.output_);
        error_ = std::move(other.error_);
    }
    return *this;
}
bool process::valid() const noexcept { return state_ && state_->pid > 0; }
std::uint64_t process::id() const noexcept { return valid() ? static_cast<std::uint64_t>(state_->pid) : 0; }
native_handle_type process::native_handle() const noexcept {
    return valid() ? state_->pidfd.value : invalid_native_handle;
}

result<native_pipe> native_pipe::create() {
    auto ends = detail::blocking_pipe();
    if (!ends) return std::unexpected(std::move(ends.error()));
    return native_pipe(std::exchange((*ends)[0].value, -1), std::exchange((*ends)[1].value, -1));
}

void native_pipe::close_read() noexcept { detail::unique_fd fd(std::exchange(read_, -1)); }
void native_pipe::close_write() noexcept { detail::unique_fd fd(std::exchange(write_, -1)); }

result<std::filesystem::path> which(const std::filesystem::path& program, const which_options& options) {
    const command cmd{.program = program, .cwd = options.cwd, .env = options.env,
                      .search_path = options.search_path};
    if (auto validated = detail::validate(cmd); !validated)
        return std::unexpected(std::move(validated.error()));
    auto cwd = detail::working_directory(cmd);
    if (!cwd) return std::unexpected(std::move(cwd.error()));
    return detail::resolve_program(cmd, *cwd, detail::effective_environment(cmd.env), true);
}

result<void> detail::terminal_access::resize(process& child, unsigned columns, unsigned rows) {
    if (detail::resize_terminal(child.stdin_pipe().native_handle(), columns, rows) < 0)
        return std::unexpected(detail::native_error("TIOCSWINSZ"));
    return {};
}

result<process> process::spawn_impl(const command& cmd, const detail::terminal_settings* terminal) {
    auto valid_command = detail::validate(cmd);
    if (!valid_command) return std::unexpected(valid_command.error());
    const auto env = detail::effective_environment(cmd.env);
    auto cwd = detail::working_directory(cmd);
    if (!cwd) return std::unexpected(cwd.error());
    auto executable = detail::resolve_program(cmd, *cwd, env);
    if (!executable) return std::unexpected(executable.error());
    std::vector<std::string> strings;
    strings.reserve(env.size());
    for (const auto& [key, value] : env) strings.push_back(key + '=' + value);
    std::vector<char*> envp;
    envp.reserve(strings.size() + 1);
    for (auto& entry : strings) envp.push_back(entry.data());
    envp.push_back(nullptr);
    std::string arg0 = cmd.program.native();
    std::vector<char*> argv;
    argv.reserve(cmd.args.size() + 2);
    argv.push_back(arg0.data());
    for (const auto& arg : cmd.args) argv.push_back(const_cast<char*>(arg.c_str()));
    argv.push_back(nullptr);

    detail::file_actions actions;
    if (actions.init_error)
        return std::unexpected(detail::native_error("posix_spawn_file_actions_init", actions.init_error));
    int rc = ::posix_spawn_file_actions_addchdir_np(&actions.value, cwd->c_str());
    if (rc) return std::unexpected(detail::native_error("posix_spawn_file_actions_addchdir_np", rc));

    for (const auto* spec : {&cmd.in, &cmd.out, &cmd.err}) {
        if (spec->kind == redirect_kind::native && ::fcntl(spec->handle, F_GETFD) < 0)
            return std::unexpected(detail::native_error("validate native standard stream"));
    }
    auto staged = detail::stage_descriptors(cmd);
    if (!staged) return std::unexpected(std::move(staged.error()));

    std::array<detail::redirection, 3> redirects;
    const std::array<const redirect*, 3> requests{&cmd.in, &cmd.out, &cmd.err};
    std::array<char, 256> slave{};
    if (terminal) {
        detail::unique_fd master(::posix_openpt(O_RDWR | O_NOCTTY | O_NONBLOCK | O_CLOEXEC));
        if (master.value < 0) return std::unexpected(detail::native_error("posix_openpt"));
        auto elevated = detail::above_stdio(std::move(master));
        if (!elevated) return std::unexpected(std::move(elevated.error()));
        master = std::move(*elevated);
        if (::grantpt(master.value) < 0 || ::unlockpt(master.value) < 0)
            return std::unexpected(detail::native_error("unlock PTY"));
        rc = ::ptsname_r(master.value, slave.data(), slave.size());
        if (rc) return std::unexpected(detail::native_error("ptsname_r", rc));
        if (detail::resize_terminal(master.value, terminal->columns, terminal->rows) < 0)
            return std::unexpected(detail::native_error("initial TIOCSWINSZ"));
        if (terminal->raw) {
            termios mode{};
            if (::tcgetattr(master.value, &mode) < 0)
                return std::unexpected(detail::native_error("tcgetattr PTY"));
            ::cfmakeraw(&mode);
            if (::tcsetattr(master.value, TCSANOW, &mode) < 0)
                return std::unexpected(detail::native_error("tcsetattr PTY"));
        }
        const int reader = ::fcntl(master.value, F_DUPFD_CLOEXEC, 3);
        if (reader < 0) return std::unexpected(detail::native_error("duplicate PTY master"));
        detail::unique_fd master_reader(reader);
        redirects[0].parent = std::make_unique<detail::pipe_state>(std::move(master));
        redirects[1].parent = std::make_unique<detail::pipe_state>(std::move(master_reader));
        redirects[1].parent->terminal = true;
        // In the new session, opening the slave without O_NOCTTY acquires
        // it as the controlling terminal before the executable starts.
        rc = ::posix_spawn_file_actions_addopen(&actions.value, 0, slave.data(), O_RDWR, 0);
        if (!rc) rc = ::posix_spawn_file_actions_adddup2(&actions.value, 0, 1);
        if (!rc) rc = ::posix_spawn_file_actions_adddup2(&actions.value, 0, 2);
        if (rc) return std::unexpected(detail::native_error("configure PTY file actions", rc));
    } else {
        for (int target = 0; target < 3; ++target) {
            auto prepared = detail::prepare_redirect(*requests[target], target, *cwd);
            if (!prepared) return std::unexpected(prepared.error());
            redirects[target] = std::move(*prepared);
            if (requests[target]->kind == redirect_kind::stdout_stream)
                rc = ::posix_spawn_file_actions_adddup2(&actions.value, STDOUT_FILENO, STDERR_FILENO);
            else if (redirects[target].child.value >= 0)
                rc = ::posix_spawn_file_actions_adddup2(&actions.value, redirects[target].child.value, target);
            else rc = 0;
            if (rc) return std::unexpected(detail::native_error("posix_spawn_file_actions_adddup2", rc));
        }
    }
    rc = detail::map_descriptors(actions, *staged);
    if (rc) return std::unexpected(detail::native_error("configure descriptor file actions", rc));

    process child;
    child.state_ = std::make_unique<detail::process_state>();
    std::optional<detail::spawn_attributes> attributes;
    if (terminal || cmd.process_group == group::new_group) {
        attributes.emplace();
        rc = attributes->init_error;
        if (!rc && !terminal) rc = ::posix_spawnattr_setpgroup(&attributes->value, 0);
        if (!rc) rc = ::posix_spawnattr_setflags(&attributes->value,
            terminal ? POSIX_SPAWN_SETSID : POSIX_SPAWN_SETPGROUP);
        if (rc) return std::unexpected(detail::native_error("configure spawn process group", rc));
        child.state_->grouped = cmd.process_group == group::new_group;
    }
    if (cmd.collect_usage) child.state_->usage_start = detail::clock::now();
    rc = ::posix_spawn(&child.state_->pid, executable->c_str(), &actions.value,
                       attributes ? &attributes->value : nullptr,
                       argv.data(), envp.data());
    if (rc) {
        child.state_->pid = -1;
        return std::unexpected(detail::native_error("posix_spawn", rc));
    }
    child.input_ = pipe_writer(std::move(redirects[0].parent));
    child.output_ = pipe_reader(std::move(redirects[1].parent));
    child.error_ = pipe_reader(std::move(redirects[2].parent));
#ifdef SYS_pidfd_open
    const int pidfd = static_cast<int>(::syscall(SYS_pidfd_open, child.state_->pid, 0));
    if (pidfd >= 0) {
        auto elevated = detail::above_stdio(detail::unique_fd(pidfd));
        if (elevated) child.state_->pidfd = std::move(*elevated);
    }
#endif
    return child;
}

std::optional<process_usage> process::usage() const noexcept {
    return state_ ? state_->usage : std::nullopt;
}

result<std::optional<exit_status>> process::try_wait() {
    if (!valid()) return std::unexpected(detail::native_error("wait invalid process", ECHILD));
    if (state_->status) return state_->status;
    if (state_->grouped) {
        // Keep the leader waitable until group signaling completes, so its
        // numeric ID cannot be recycled into an unrelated group.
        siginfo_t info{};
        if (const int rc = state_->observe_exit(info))
            return std::unexpected(detail::native_error("waitid process group leader", rc));
        if (!info.si_pid) return std::optional<exit_status>{};
        if (const int rc = state_->signal_group(SIGKILL))
            return std::unexpected(detail::native_error("close process group", rc));
    }
    int status;
    pid_t pid;
    rusage native{};
    do {
        pid = state_->usage_start ? ::wait4(state_->pid, &status, WNOHANG, &native)
                                  : ::waitpid(state_->pid, &status, WNOHANG);
    } while (pid < 0 && errno == EINTR);
    if (pid < 0) return std::unexpected(detail::native_error(state_->usage_start ? "wait4" : "waitpid"));
    if (pid == 0) return std::optional<exit_status>{};
    if (state_->usage_start) state_->record_usage(native);
    state_->status = detail::decode_status(status);
    state_->pidfd.reset();
    return state_->status;
}

result<exit_status> process::wait(std::optional<milliseconds> timeout, std::stop_token stop) {
    if (timeout && timeout->count() < 0)
        return std::unexpected(detail::invalid("negative wait timeout"));
    const auto until = detail::after(timeout);
    detail::stop_registration cancel;
    auto attached = cancel.attach(stop);
    if (!attached) return std::unexpected(attached.error());
    for (;;) {
        auto status = try_wait();
        if (!status) return std::unexpected(status.error());
        if (*status) return **status;
        if (stop.stop_requested())
            return std::unexpected(error{std::make_error_code(std::errc::operation_canceled), "wait"});
        if (until && detail::clock::now() >= *until)
            return std::unexpected(error{std::make_error_code(std::errc::timed_out), "wait"});
        std::array<pollfd, 2> fds{{{state_->pidfd.value, POLLIN, 0}, {cancel.fd.value, POLLIN, 0}}};
        const int interval = state_->pidfd.value >= 0 ? INT_MAX : 20;
        const int n = ::poll(fds.data(), fds.size(), detail::timeout_ms(until, interval));
        if (n < 0 && errno != EINTR) return std::unexpected(detail::native_error("poll process"));
        if (n > 0 && ((fds[0].revents | fds[1].revents) & POLLNVAL))
            return std::unexpected(detail::native_error("poll process descriptor", EBADF));
    }
}

result<void> process::interrupt() {
    if (!valid()) return std::unexpected(detail::native_error("interrupt invalid process", ECHILD));
    const int rc = state_->signal_owned(SIGINT);
    if (rc) return std::unexpected(detail::native_error("interrupt child or group", rc));
    return {};
}

result<void> process::request_exit() {
    if (!valid()) return std::unexpected(detail::native_error("request_exit invalid process", ECHILD));
    const int rc = state_->signal_owned(SIGTERM);
    if (rc) return std::unexpected(detail::native_error("request exit of child or group", rc));
    return {};
}

result<void> process::terminate() {
    if (!valid()) return std::unexpected(detail::native_error("terminate invalid process", ECHILD));
    const int rc = state_->signal_owned(SIGKILL);
    if (rc) return std::unexpected(detail::native_error("kill child or group", rc));
    return {};
}

result<completion> process::pump(const io_options& options, const shutdown_options* shutdown) {
    if (!valid()) return std::unexpected(detail::native_error("communicate invalid process", ECHILD));
    if (options.buffer_size == 0 || options.buffer_size > static_cast<std::size_t>(SSIZE_MAX))
        return std::unexpected(detail::invalid("buffer_size must be in [1, SSIZE_MAX]"));
    if ((options.timeout && options.timeout->count() < 0) || options.post_exit_drain_timeout.count() < 0)
        return std::unexpected(detail::invalid("negative communicate timeout"));
    if (!options.input.empty() && !input_.valid())
        return std::unexpected(detail::invalid("input bytes require an owned stdin pipe"));

    try {
        completion result;
        auto until = detail::after(shutdown ? std::optional(shutdown->grace_period) : options.timeout);
        bool requested_exit = false;
        detail::deadline drain_until;
        std::vector<std::byte> buffer(options.buffer_size);
        detail::stop_registration cancel;
        auto attached = cancel.attach(options.stop);
        if (!attached) return std::unexpected(attached.error());
        std::size_t input_position = 0;
        if (options.input.empty() && (!shutdown || shutdown->close_stdin)) input_.close();

        auto fail_io = [&](error failure) {
            if (result.reason == completion_reason::exited) result.reason = completion_reason::io_error;
            if (!result.failure) result.failure = std::move(failure);
        };

        auto drain = [&](pipe_reader& pipe, channel which, bool capture, std::string& text,
                         std::uint64_t& bytes, bool& truncated, unsigned budget) {
            while (pipe.valid() && budget-- != 0) {
                const auto n = ::read(pipe.state_->handle.value, buffer.data(), buffer.size());
                if (n == 0) { pipe.close(); return; }
                if (n < 0) {
                    if (errno == EAGAIN || errno == EWOULDBLOCK || errno == EINTR) return;
                    fail_io(detail::native_error("read captured pipe"));
                    pipe.close(); result.output_incomplete = true;
                    return;
                }
                const auto count = static_cast<std::size_t>(n);
                bytes += count;
                if (capture) {
                    const auto remaining = options.max_capture_bytes - text.size();
                    const auto kept = std::min(count, remaining);
                    text.append(reinterpret_cast<const char*>(buffer.data()), kept);
                    if (kept != count) {
                        truncated = true;
                        if (options.overflow == overflow_policy::terminate && result.reason == completion_reason::exited)
                            result.reason = completion_reason::capture_limit;
                    }
                }
                if (options.on_output) options.on_output(which, std::span<const std::byte>(buffer.data(), count));
                if (result.reason != completion_reason::exited || options.stop.stop_requested()) return;
            }
        };

        auto drain_outputs = [&](unsigned budget) {
            drain(output_, channel::stdout_stream, options.capture_stdout, result.out,
                  result.stdout_bytes, result.stdout_truncated, budget);
            drain(error_, channel::stderr_stream, options.capture_stderr, result.err,
                  result.stderr_bytes, result.stderr_truncated, budget);
        };

        auto abort_pump = [&]() -> cxxproc::result<completion> {
            if (shutdown) return std::unexpected(std::move(*result.failure));
            if (input_position < options.input.size()) result.stdin_closed_early = true;
            input_.close();
            auto killed = terminate();
            if (!killed) fail_io(killed.error());
            if (killed) {
                auto status = wait();
                if (status) result.status = *status;
                else fail_io(status.error());
            }
            // The direct child cannot write after wait(). Drain a bounded amount
            // already in the pipes, then close even if descendants retain them.
            // Temporarily allow several chunks despite the original stop reason.
            const auto original_reason = result.reason;
            for (unsigned round = 0; round < 16 && (output_.valid() || error_.valid()); ++round) {
                const auto before = result.stdout_bytes + result.stderr_bytes;
                drain_outputs(1);
                if (result.stdout_bytes + result.stderr_bytes == before) break;
            }
            result.reason = original_reason;
            result.output_incomplete = result.output_incomplete || output_.valid() || error_.valid();
            output_.close(); error_.close();
            if (state_->status) result.status = *state_->status;
            return result;
        };

        for (;;) {
            auto status = try_wait();
            if (!status) { fail_io(status.error()); return abort_pump(); }
            if (*status && !drain_until) {
                result.status = **status;
                drain_until = detail::after(options.post_exit_drain_timeout);
                if (input_.valid()) {
                    if (input_position < options.input.size()) result.stdin_closed_early = true;
                    input_.close();
                }
            }

            if (*status && !output_.valid() && !error_.valid()) return result;
            if (options.stop.stop_requested()) {
                result.reason = completion_reason::cancelled;
                return abort_pump();
            }
            if (shutdown && *status) until.reset();
            if (shutdown && until && detail::clock::now() >= *until) {
                if (!requested_exit) {
                    auto requested = request_exit();
                    if (!requested && requested.error().code != std::errc::operation_not_supported)
                        return std::unexpected(std::move(requested.error()));
                    requested_exit = true;
                    until = detail::after(shutdown->terminate_after);
                } else {
                    if (!shutdown->force)
                        return std::unexpected(error{std::make_error_code(std::errc::timed_out), "shutdown"});
                    auto killed = terminate();
                    if (!killed) return std::unexpected(std::move(killed.error()));
                    until.reset();
                }
                continue;
            }
            if (!shutdown && until && detail::clock::now() >= *until) {
                result.reason = completion_reason::timed_out;
                return abort_pump();
            }

            // A finite quota prevents an always-readable producer from starving
            // the other channel, cancellation, or deadlines.
            drain_outputs(4);
            if (result.reason != completion_reason::exited) return abort_pump();
            if (!shutdown && input_.valid()) {
                const auto remaining = options.input.size() - input_position;
                const auto amount = std::min(remaining, buffer.size());
                const auto n = detail::write_without_sigpipe(input_.state_->handle.value,
                    options.input.data() + input_position, amount);
                if (n > 0) {
                    input_position += static_cast<std::size_t>(n);
                    result.input_bytes = input_position;
                    if (input_position == options.input.size()) input_.close();
                } else if (n < 0 && errno == EPIPE) {
                    result.stdin_closed_early = true; input_.close();
                } else if (n < 0 && errno != EAGAIN && errno != EWOULDBLOCK && errno != EINTR) {
                    fail_io(detail::native_error("write child stdin")); return abort_pump();
                }
            }

            if (*status && !output_.valid() && !error_.valid()) return result;
            if (drain_until && detail::clock::now() >= *drain_until) {
                result.reason = completion_reason::drain_timeout;
                result.output_incomplete = output_.valid() || error_.valid();
                output_.close(); error_.close();
                return result;
            }

            detail::deadline next = until;
            if (drain_until && (!next || *drain_until < *next)) next = drain_until;
            std::array<pollfd, 5> fds{{
                {!shutdown && input_.valid() ? input_.state_->handle.value : -1, POLLOUT, 0},
                {output_.valid() ? output_.state_->handle.value : -1, POLLIN, 0},
                {error_.valid() ? error_.state_->handle.value : -1, POLLIN, 0},
                {state_->status ? -1 : state_->pidfd.value, POLLIN, 0},
                {cancel.fd.value, POLLIN, 0}
            }};
            const int interval = !state_->status && state_->pidfd.value < 0 ? 20 : INT_MAX;
            const int n = ::poll(fds.data(), fds.size(), detail::timeout_ms(next, interval));
            if (n < 0 && errno != EINTR) {
                fail_io(detail::native_error("poll subprocess pipes")); return abort_pump();
            }
            for (const auto& fd : fds) {
                if (fd.revents & POLLNVAL) {
                    fail_io(detail::native_error("poll subprocess descriptor", EBADF));
                    return abort_pump();
                }
            }
        }
    } catch (...) {
        if (!shutdown) {
            input_.close(); output_.close(); error_.close();
            state_->cleanup();
        }
        throw;
    }
}

} // namespace cxxproc
