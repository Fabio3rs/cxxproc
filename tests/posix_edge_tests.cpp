#include <array>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <expected>
#include <filesystem>
#include <functional>
#include <iostream>
#include <memory>
#include <optional>
#include <span>
#include <stdexcept>
#include <stop_token>
#include <string>
#include <string_view>
#include <system_error>
#include <utility>
#include <vector>
#include <cerrno>
#include <fcntl.h>
#include <pthread.h>
#include <signal.h>
#include <unistd.h>

import cxxproc;

namespace {
std::filesystem::path fixture;
int passed = 0;
int failed = 0;

void require(bool condition, std::string_view message) {
    if (!condition) throw std::runtime_error(std::string(message));
}
template<class T> T must(cxxproc::result<T> value) {
    if (!value) throw std::runtime_error(value.error().message());
    return std::move(*value);
}
cxxproc::command cmd(std::vector<std::string> args) {
    return {.program=fixture, .args=std::move(args)};
}
void test(std::string_view name, const std::function<void()>& action) {
    try { action(); ++passed; std::cout << "PASS " << name << '\n'; }
    catch (const std::exception& e) { ++failed; std::cerr << "FAIL " << name << ": " << e.what() << '\n'; }
}

struct fd {
    int value = -1;
    fd() = default;
    explicit fd(int v) : value(v) {}
    fd(fd&& other) noexcept : value(std::exchange(other.value, -1)) {}
    ~fd() { close(); }
    void close() noexcept { if (int n = std::exchange(value, -1); n >= 0) ::close(n); }
};

struct saved_stdio {
    std::array<int, 3> handles;
    saved_stdio() {
        std::cout.flush(); std::cerr.flush();
        handles.fill(-1);
        for (int i = 0; i < 3; ++i) handles[i] = ::fcntl(i, F_DUPFD_CLOEXEC, 3);
    }
    ~saved_stdio() { restore(); }
    void restore() noexcept {
        for (int i = 0; i < 3; ++i) {
            const int handle = std::exchange(handles[i], -1);
            if (handle >= 0) { ::dup2(handle, i); ::close(handle); }
        }
    }
};

std::pair<fd, fd> pipe_pair() {
    int handles[2];
    require(::pipe2(handles, O_CLOEXEC) == 0, "pipe2 fixture failed");
    return {fd(handles[0]), fd(handles[1])};
}

std::string read_all(int handle) {
    std::array<char, 1024> buffer;
    std::string result;
    for (;;) {
        const auto n = ::read(handle, buffer.data(), buffer.size());
        if (n == 0) return result;
        if (n < 0 && errno == EINTR) continue;
        require(n > 0, "fixture pipe read failed");
        result.append(buffer.data(), static_cast<std::size_t>(n));
    }
}

struct signal_mask_restore {
    sigset_t value{};
    signal_mask_restore() { require(::pthread_sigmask(SIG_SETMASK, nullptr, &value) == 0, "query mask"); }
    ~signal_mask_restore() { ::pthread_sigmask(SIG_SETMASK, &value, nullptr); }
};

bool same_mask(const sigset_t& a, const sigset_t& b) {
    for (int signal = 1; signal < NSIG; ++signal)
        if (::sigismember(&a, signal) != ::sigismember(&b, signal)) return false;
    return true;
}

cxxproc::process child_with_closed_stdin() {
    auto child = must(cxxproc::spawn(cmd({"close_stdin"})));
    std::array<std::byte, 100> buffer;
    const auto count = must(child.stdout_pipe().read_some(buffer, std::chrono::seconds(1)));
    require(count != 0, "child did not announce stdin close");
    return child;
}
}

int main(int argc, char** argv) {
    if (argc != 2) { std::cerr << "usage: cxxproc_posix_edge_tests /path/to/child\n"; return 2; }
    fixture = std::filesystem::absolute(argv[1]);

    test("all parent standard descriptors may be closed", [] {
        saved_stdio original;
        for (int i = 0; i < 3; ++i) ::close(i);
        auto result = cxxproc::run(cmd({"echo"}), {.input="abc", .timeout=std::chrono::seconds(2)});
        original.restore();
        auto r = must(std::move(result));
        require(r.success() && r.out == "abc", "low descriptors collided with redirection");
    });

    test("inherited stdout survives FD_CLOEXEC on original descriptor", [] {
        saved_stdio original;
        auto [reader, writer] = pipe_pair();
        require(::dup2(writer.value, STDOUT_FILENO) >= 0, "map stdout");
        writer.close();
        require(::fcntl(STDOUT_FILENO, F_SETFD, FD_CLOEXEC) == 0, "set stdout CLOEXEC");
        auto c = cmd({"args", "inherited"});
        c.out = cxxproc::redirect::inherit();
        auto result = cxxproc::run(c, {.timeout=std::chrono::seconds(2)});
        original.restore();
        const auto bytes = read_all(reader.value);
        require(must(std::move(result)).success(), "inherited stdout child failed");
        require(bytes == "9:inherited\n", "stdout closed during exec");
    });

    test("inherited stdin survives FD_CLOEXEC on original descriptor", [] {
        saved_stdio original;
        auto [reader, writer] = pipe_pair();
        require(::write(writer.value, "abc", 3) == 3, "feed stdin fixture");
        writer.close();
        require(::dup2(reader.value, STDIN_FILENO) >= 0, "map stdin");
        reader.close();
        require(::fcntl(STDIN_FILENO, F_SETFD, FD_CLOEXEC) == 0, "set stdin CLOEXEC");
        auto c = cmd({"echo"});
        c.in = cxxproc::redirect::inherit();
        auto result = cxxproc::run(c, {.timeout=std::chrono::seconds(2)});
        original.restore();
        const auto r = must(std::move(result));
        require(r.success() && r.out == "abc", "stdin closed during exec");
    });

    test("existing pending SIGPIPE and caller mask are preserved", [] {
        auto child = child_with_closed_stdin();
        signal_mask_restore original;
        sigset_t block, before, after, pending;
        ::sigemptyset(&block); ::sigaddset(&block, SIGPIPE);
        require(::pthread_sigmask(SIG_BLOCK, &block, nullptr) == 0, "block SIGPIPE");
        require(::pthread_sigmask(SIG_SETMASK, nullptr, &before) == 0, "capture blocked mask");
        require(::raise(SIGPIPE) == 0, "queue preexisting SIGPIPE");
        const auto result = child.stdin_pipe().write_some(std::as_bytes(std::span("x", 1)));
        require(!result && result.error().code == std::errc::broken_pipe, "expected EPIPE");
        require(::sigpending(&pending) == 0 && ::sigismember(&pending, SIGPIPE) == 1,
                "preexisting pending SIGPIPE was consumed");
        require(::pthread_sigmask(SIG_SETMASK, nullptr, &after) == 0 && same_mask(before, after),
                "thread signal mask changed");
        const timespec zero{};
        require(::sigtimedwait(&block, nullptr, &zero) == SIGPIPE, "consume fixture's own signal");
        child.close_stdin();
        require(must(child.wait()).success(), "closed stdin fixture exit");
    });

    test("new SIGPIPE is suppressed without changing disposition or mask", [] {
        auto child = child_with_closed_stdin();
        signal_mask_restore original;
        sigset_t block, before, after, pending;
        ::sigemptyset(&block); ::sigaddset(&block, SIGPIPE);
        require(::pthread_sigmask(SIG_UNBLOCK, &block, nullptr) == 0, "unblock SIGPIPE");
        require(::pthread_sigmask(SIG_SETMASK, nullptr, &before) == 0, "capture unblocked mask");
        struct sigaction disposition_before{}, disposition_after{};
        require(::sigaction(SIGPIPE, nullptr, &disposition_before) == 0, "capture disposition");
        const auto result = child.stdin_pipe().write_some(std::as_bytes(std::span("x", 1)));
        require(!result && result.error().code == std::errc::broken_pipe, "expected EPIPE without death");
        require(::pthread_sigmask(SIG_SETMASK, nullptr, &after) == 0 && same_mask(before, after),
                "thread signal mask changed");
        require(::sigaction(SIGPIPE, nullptr, &disposition_after) == 0 &&
                disposition_before.sa_handler == disposition_after.sa_handler &&
                disposition_before.sa_flags == disposition_after.sa_flags &&
                same_mask(disposition_before.sa_mask, disposition_after.sa_mask), "global disposition changed");
        require(::sigpending(&pending) == 0 && ::sigismember(&pending, SIGPIPE) == 0,
                "write left a new pending SIGPIPE");
        child.close_stdin();
        require(must(child.wait()).success(), "closed stdin fixture exit");
    });

    std::cout << passed << " passed; " << failed << " failed\n";
    return failed ? 1 : 0;
}
