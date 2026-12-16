#include <array>
#include <atomic>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <cstdlib>
#include <exception>
#include <filesystem>
#include <fstream>
#include <functional>
#include <iostream>
#include <iterator>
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
#else
#include <cerrno>
#include <fcntl.h>
#include <signal.h>
#include <sys/wait.h>
#include <unistd.h>
#endif

import cxxproc;

using namespace std::chrono_literals;
namespace fs = std::filesystem;
using cxxproc::command;
using cxxproc::completion_reason;
using cxxproc::redirect;

namespace {
fs::path fixture;
fs::path temporary;
int passed = 0;
int failed = 0;

void require(bool value, std::string_view message) {
    if (!value) throw std::runtime_error(std::string{message});
}
template<class T> T must(cxxproc::result<T> value) {
    if (!value) throw std::runtime_error(value.error().message());
    return std::move(*value);
}
void must(cxxproc::result<void> value) {
    if (!value) throw std::runtime_error(value.error().message());
}
command cmd(std::vector<std::string> args) {
    command value;
    value.program = fixture;
    value.args = std::move(args);
    return value;
}
void test(std::string_view name, const std::function<void()>& action) {
    try {
        action();
        ++passed;
        std::cout << "PASS " << name << '\n';
    } catch (const std::exception& e) {
        ++failed;
        std::cerr << "FAIL " << name << ": " << e.what() << '\n';
    }
}
std::string read_file(const fs::path& path) {
    std::ifstream stream{path, std::ios::binary};
    return {std::istreambuf_iterator<char>{stream}, {}};
}
std::string binary_input(std::size_t size) {
    std::string value(size, '\0');
    for (std::size_t i = 0; i < size; ++i) value[i] = static_cast<char>(i % 256);
    return value;
}
#ifndef _WIN32
void require_reaped(std::uint64_t id) {
    int status = 0;
    errno = 0;
    require(::waitpid(static_cast<pid_t>(id), &status, WNOHANG) == -1 && errno == ECHILD,
            "direct child must already be reaped");
}
#endif
}

int main(int argc, char** argv) {
    if (argc != 2) { std::cerr << "usage: cxxproc_tests /path/to/child\n"; return 2; }
    fixture = fs::absolute(argv[1]);
    temporary = fs::temp_directory_path() /
        ("cxxproc-tests-" + std::to_string(std::chrono::steady_clock::now().time_since_epoch().count()));
    fs::create_directories(temporary);
    struct cleanup { fs::path dir; ~cleanup() { std::error_code e; fs::remove_all(dir, e); } } guard{temporary};

    test("empty input closes stdin and reaches EOF", [] {
        auto r = must(cxxproc::run(cmd({"echo"})));
        require(r.success() && r.out.empty() && r.err.empty(), "empty echo result");
    });
    test("binary payload preserves NUL and all byte values", [] {
        const auto input = binary_input(1024 * 1024 + 17);
        auto r = must(cxxproc::run(cmd({"echo"}), {.input=input, .timeout=5s}));
        require(r.success() && r.out == input, "binary echo mismatch");
        require(r.input_bytes == input.size() && r.stdout_bytes == input.size(), "byte counters");
    });
    test("closing stdin preserves queued bytes for a delayed reader", [] {
        const auto input = binary_input(257);
        auto r = must(cxxproc::run(cmd({"delayed_echo", "40"}), {.input=input, .timeout=2s}));
        require(r.success() && r.out == input, "queued bytes lost after closing the writer");
    });
    test("concurrent input and both saturated outputs", [] {
        constexpr std::size_t size = 2 * 1024 * 1024;
        const auto input = binary_input(size + 9);
        auto r = must(cxxproc::run(cmd({"duplex", std::to_string(size)}), {.input=input, .timeout=5s}));
        require(r.success(), "duplex did not complete");
        require(r.out == std::string(size, 'O') + input, "stdout incomplete");
        require(r.err == std::string(size, 'E'), "stderr incomplete");
    });
    test("arguments are literal and empty args survive", [] {
        const std::vector<std::string> args{"", "two words", "quote\"here", "tail\\", "a\\\\\"b", "$HOME; echo nope", "a\tb"};
        auto c = cmd({"args"});
        c.args.insert(c.args.end(), args.begin(), args.end());
        std::string expected;
        for (const auto& arg : args) expected += std::to_string(arg.size()) + ':' + arg + '\n';
        auto r = must(cxxproc::run(c));
        require(r.success() && r.out == expected, "argument serialization");
    });
    test("nonzero exit is a child result, not a spawn error", [] {
        auto r = must(cxxproc::run(cmd({"exit", "17"})));
        require(r.reason == completion_reason::exited && r.status.code == 17 && !r.success(), "exit17");
    });
#ifdef _WIN32
    test("exit code 259 is a completed process", [] {
        auto r = must(cxxproc::run(cmd({"exit", "259"}), {.timeout=2s}));
        require(r.reason == completion_reason::exited && r.status.code == 259, "259 mistaken for STILL_ACTIVE");
    });
#endif
    test("environment replacement, removal and empty value", [] {
        auto c = cmd({"env", "CXXPROC_A", "CXXPROC_B", "CXXPROC_C", "PATH"});
        c.env = {.inherit=false, .changes={{"CXXPROC_A", "hello world"}, {"CXXPROC_B", ""},
            {"CXXPROC_C", "before"}, {"CXXPROC_C", std::nullopt}}};
        auto r = must(cxxproc::run(c));
        require(r.success(), "env child failed");
        require(r.out == "CXXPROC_A=hello world\nCXXPROC_B=\nCXXPROC_C=<absent>\nPATH=<absent>\n", "env contents");
    });
    test("child cwd does not change parent cwd", [] {
        const auto original = fs::current_path();
        auto c = cmd({"cwd"});
        c.cwd = temporary;
        auto r = must(cxxproc::run(c));
        const auto bytes = temporary.u8string();
        require(r.success() && r.out == std::string(reinterpret_cast<const char*>(bytes.data()), bytes.size()), "cwd output");
        require(fs::current_path() == original, "parent cwd changed");
    });
    test("executable lookup uses child PATH", [] {
        auto c = cmd({"exit", "0"});
        c.program = fixture.filename();
        c.cwd = temporary;
        c.env = {.inherit=false, .changes={{"PATH", fixture.parent_path().string()}}};
        require(must(cxxproc::run(c)).success(), "effective PATH search");
    });
    test("empty PATH entry resolves against child cwd", [] {
        auto c = cmd({"exit", "0"});
        c.program = fixture.filename();
        c.cwd = fixture.parent_path();
        c.env = {.inherit=false, .changes={{"PATH", ""}}};
        require(must(cxxproc::run(c)).success(), "cwd-relative PATH");
    });
    test("missing PATH has no hidden executable search", [] {
        auto c = cmd({"exit", "0"});
        c.program = fixture.filename();
        c.cwd = fixture.parent_path();
        c.env = {.inherit=false};
        require(!cxxproc::run(c), "absent PATH should fail");
        c.search_path = false;
        require(must(cxxproc::run(c)).success(), "explicit relative executable");
    });
    test("which shares cwd, child PATH and explicit resolution with spawn", [] {
        const auto name = fixture.filename();
        cxxproc::which_options options{.cwd = fixture.parent_path(),
                                       .env = {.inherit = false, .changes = {{"PATH", ""}}}};
        require(fs::equivalent(must(cxxproc::which(name, options)), fixture), "empty PATH entry");
#ifdef _WIN32
        require(fs::equivalent(must(cxxproc::which(name.stem(), options)), fixture), "exe suffix");
#endif
        options.env.changes.emplace_back("PATH", std::nullopt);
        auto absent = cxxproc::which(name, options);
        require(!absent && absent.error().code == std::errc::no_such_file_or_directory, "unset PATH");
        require(fs::equivalent(must(cxxproc::which(fs::path(".") / name, options)), fixture),
                "explicit relative path");
        options.search_path = false;
        const auto found = must(cxxproc::which(name, options));
        require(fs::equivalent(found, fixture) && must(cxxproc::run({.program = found, .args = {"exit", "0"}})).success(),
                "resolved executable does not spawn");
        const auto missing = cxxproc::which(temporary / "absent.exe", options);
        require(!missing && missing.error().code == std::errc::no_such_file_or_directory,
                "missing explicit executable");
    });
    test("which distinguishes unusable and absent candidates", [] {
        const auto name = fixture.filename();
        const auto denied_path = temporary / name;
#ifdef _WIN32
        fs::create_directory(denied_path);
#else
        std::ofstream denied_file(denied_path);
        denied_file.close();
        fs::permissions(denied_path, fs::perms::owner_read, fs::perm_options::replace);
#endif
        cxxproc::which_options options{.cwd = temporary,
                                       .env = {.inherit = false, .changes = {{"PATH", ""}}}};
        const auto denied = cxxproc::which(name, options);
        require(!denied && denied.error().code == std::errc::permission_denied,
                "unusable candidate reported as absent");
#ifdef _WIN32
        constexpr char separator = ';';
#else
        constexpr char separator = ':';
#endif
        options.env.changes.front().second = separator + fixture.parent_path().string();
        require(fs::equivalent(must(cxxproc::which(name, options)), fixture), "search did not skip unusable candidate");
        fs::remove(denied_path);
    });
#ifdef _WIN32
    test("additional handle is duplicated and made available to the child", [] {
        auto link = must(cxxproc::native_pipe::create());
        auto spec = cmd({"extra_channel", "CXXPROC_TEST_HANDLE"});
        spec.env = {.inherit = false};
        spec.extra_handles.push_back({link.write_handle(), "CXXPROC_TEST_HANDLE"});
        auto child = must(cxxproc::spawn(spec));
        DWORD flags = 0;
        require(GetHandleInformation(link.write_handle(), &flags) && !(flags & HANDLE_FLAG_INHERIT),
                "original handle must remain non-inheritable");
        link.close_write();
        require(must(child.wait(2s)).success(), "child could not use inherited handle");
        char byte = 0;
        DWORD read = 0;
        require(ReadFile(link.read_handle(), &byte, 1, &read, nullptr) && read == 1 && byte == 'X',
                "extra handle data");
        spec.extra_handles = {{link.read_handle(), "KEY"}, {link.read_handle(), "key"}};
        const auto duplicate = cxxproc::spawn(spec);
        require(!duplicate && duplicate.error().code == std::errc::invalid_argument,
                "case-insensitive handle name collision");
    });
#endif
    test("resource usage is opt-in and cached with the exit status", [] {
        require(!must(cxxproc::run(cmd({"exit", "0"}))).usage, "default should not sample usage");
        auto spec = cmd({"flood", "65536"});
        spec.collect_usage = true;
        auto child = must(cxxproc::spawn(spec));
        require(!child.usage(), "usage sampled before observing the exit");
        const auto completed = must(child.communicate({.timeout = 3s}));
        require(completed.success() && completed.usage && completed.usage->elapsed.count() > 0,
                "completion missing process timing");
        const auto cached = child.usage();
        require(cached && cached->elapsed == completed.usage->elapsed && !cached->group,
                "usage was not cached or unexpectedly included a group");
        require(cached->child.user_cpu && cached->child.kernel_cpu, "missing CPU observations");
#ifndef _WIN32
        require(cached->child.peak_resident_bytes && *cached->child.peak_resident_bytes > 0,
                "Linux peak RSS was not reported");
        require(cached->child.read_operations && cached->child.write_operations && !cached->child.read_bytes,
                "Linux block operation accounting");
#endif
        const auto waited = must(child.wait(0ms));
        require(waited.success() && child.usage()->elapsed == cached->elapsed, "cached sample changed after wait");
    });
    test("group accounting is distinct from the leader's usage", [] {
        auto spec = cmd({"group_descendant", "1"});
        spec.process_group = cxxproc::group::new_group;
        spec.collect_usage = true;
        const auto completed = must(cxxproc::run(spec, {.timeout = 3s}));
        require(completed.success() && completed.usage && completed.usage->child.user_cpu, "leader accounting");
#ifdef _WIN32
        require(completed.usage->group && completed.usage->active_group_processes, "job accounting unavailable");
        require(*completed.usage->active_group_processes > 0, "no live job member at accounting snapshot");
#else
        require(!completed.usage->group && !completed.usage->active_group_processes,
                "Linux group totals must be unavailable");
#endif
    });
    test("capture limit preserves draining and counters", [] {
        constexpr std::size_t size = 1024 * 1024;
        auto r = must(cxxproc::run(cmd({"flood", std::to_string(size)}), {.timeout=5s, .max_capture_bytes=1234}));
        require(r.success(), "truncation should still complete");
        require(r.out.size() == 1234 && r.err.size() == 1234, "bounded capture");
        require(r.stdout_bytes == size && r.stderr_bytes == size, "must keep draining after limit");
        require(r.stdout_truncated && r.stderr_truncated, "truncation flags");
    });
    test("stream callback avoids capture and runs on caller", [] {
        std::uint64_t out = 0, err = 0;
        const auto caller = std::this_thread::get_id();
        auto r = must(cxxproc::run(cmd({"flood", "1048576"}), {
            .timeout=5s, .capture_stdout=false, .capture_stderr=false,
            .on_output=[&](cxxproc::channel ch, std::span<const std::byte> chunk) {
                require(std::this_thread::get_id() == caller, "callback thread changed");
                (ch == cxxproc::channel::stdout_stream ? out : err) += chunk.size();
            }}));
        require(r.success() && r.out.empty() && r.err.empty(), "no capture");
        require(out == 1048576 && err == 1048576, "callback byte counts");
    });
    test("terminate on capture overflow stops infinite producer", [] {
        auto r = must(cxxproc::run(cmd({"forever"}), {.timeout=5s, .max_capture_bytes=4096,
            .overflow=cxxproc::overflow_policy::terminate}));
        require(r.reason == completion_reason::capture_limit, "overflow reason");
        require(r.out.size() <= 4096 && r.err.size() <= 4096, "overflow storage bound");
    });
    test("timeout returns partial output and reaps child", [] {
        auto child = must(cxxproc::spawn(cmd({"sleep", "5000"})));
        const auto id = child.id();
        const auto begin = std::chrono::steady_clock::now();
        auto r = must(child.communicate({.timeout=80ms}));
        require(r.reason == completion_reason::timed_out, "timeout reason");
        require(r.out == "ready\n", "partial output lost");
        require(std::chrono::steady_clock::now() - begin < 2s, "timeout cleanup too slow");
#ifndef _WIN32
        require_reaped(id);
#else
        (void)id;
#endif
    });
    test("stop_token wakes an idle communication loop", [] {
        std::stop_source source;
        std::jthread stopper{[&] { std::this_thread::sleep_for(50ms); source.request_stop(); }};
        auto r = must(cxxproc::run(cmd({"sleep", "5000"}), {.timeout=5s, .stop=source.get_token()}));
        require(r.reason == completion_reason::cancelled, "cancel reason");
    });
    test("deadline remains responsive under endless output", [] {
        auto r = must(cxxproc::run(cmd({"forever"}), {.timeout=80ms,
            .capture_stdout=false, .capture_stderr=false}));
        require(r.reason == completion_reason::timed_out, "busy producer evaded deadline");
        require(r.stdout_bytes > 0 && r.stderr_bytes > 0, "both outputs make progress");
    });
    test("early stdin closure is reported without SIGPIPE", [] {
        const std::string input(2 * 1024 * 1024, 'X');
        auto r = must(cxxproc::run(cmd({"close_stdin"}), {.input=input, .timeout=5s}));
        require(r.success() && r.stdin_closed_early && r.input_bytes < input.size(), "early close flags");
        require(r.out == "input closed\n", "output after input rejection");
    });
    test("redirection files, relative cwd, append and stderr merge", [] {
        auto c = cmd({"flood", "2048"});
        c.cwd = temporary;
        c.out = redirect::file("capture.bin");
        c.err = redirect::to_stdout();
        require(must(cxxproc::run(c)).success(), "file+merge run");
        c.out = redirect::file("capture.bin", true);
        require(must(cxxproc::run(c)).success(), "append run");
        require(read_file(temporary / "capture.bin") ==
            std::string(2048, 'O') + std::string(2048, 'E') + std::string(2048, 'O') + std::string(2048, 'E'), "file data");
        auto echo = cmd({"echo"});
        echo.cwd = temporary;
        echo.in = redirect::file("capture.bin");
        require(must(cxxproc::run(echo)).out == read_file(temporary / "capture.bin"), "file stdin");
    });
    test("stderr can merge into captured stdout", [] {
        auto c = cmd({"flood", "1024"});
        c.err = redirect::to_stdout();
        auto r = must(cxxproc::run(c));
        require(r.success() && r.out == std::string(1024, 'O') + std::string(1024, 'E') && r.err.empty(), "capture merge");
    });
    test("null output performs no capture", [] {
        auto c = cmd({"flood", "1048576"});
        c.out = redirect::null();
        c.err = redirect::null();
        auto r = must(cxxproc::run(c));
        require(r.success() && r.out.empty() && r.err.empty(), "null redirection");
    });
    test("missing executable and invalid embedded NUL rejected", [] {
        auto c = cmd({"exit", "0"});
        c.program = temporary / "does-not-exist";
        require(!cxxproc::spawn(c), "missing program accepted");
        c = cmd({std::string("x\0y", 3)});
        require(!cxxproc::spawn(c), "NUL argument accepted");
        c = cmd({"exit", "0"});
        c.env.changes.emplace_back("BAD=KEY", "value");
        require(!cxxproc::spawn(c), "invalid env key accepted");
    });
    test("invalid I/O options return errors", [] {
        require(!cxxproc::run(cmd({"exit", "0"}), {.buffer_size=0}), "zero buffer accepted");
        auto c = cmd({"exit", "0"});
        c.in = redirect::null();
        require(!cxxproc::run(c, {.input="not delivered"}), "input silently ignored");
    });
    test("manual endpoint timeout and interactive I/O", [] {
        auto child = must(cxxproc::spawn(cmd({"lines"})));
        std::array<std::byte, 128> data;
        auto pending = child.stdout_pipe().read_some(data, 15ms);
        require(!pending && pending.error().code == std::errc::timed_out, "read deadline");
        must(child.stdin_pipe().write_all("hello\n", 1s));
        std::string response;
        while (response.find('\n') == std::string::npos) {
            auto n = must(child.stdout_pipe().read_some(data, 1s));
            require(n > 0, "unexpected EOF during interactive reply");
            response.append(reinterpret_cast<char*>(data.data()), n);
        }
        require(response == "reply:hello\n", "interactive reply");
        child.close_stdin();
        require(must(child.wait(1s)).success(), "interactive exit");
        require(must(child.stdout_pipe().read_some(data, 1s)) == 0, "EOF after close");
    });
    test("released endpoints can be adopted and used after transfer", [] {
        auto child = must(cxxproc::spawn(cmd({"echo"})));
#ifdef _WIN32
        require(child.native_handle() != cxxproc::invalid_native_handle, "process handle");
#endif
        const auto input_handle = child.stdin_pipe().native_handle();
        auto writer = must(cxxproc::pipe_writer::adopt(child.stdin_pipe().release()));
        auto reader = must(cxxproc::pipe_reader::adopt(child.stdout_pipe().release()));
        require(writer.native_handle() == input_handle, "adopted original input handle");
        require(!child.stdin_pipe().valid() && !child.stdout_pipe().valid(), "old owners invalid");
        must(writer.write_all("x", 1s));
        writer.close();
        std::byte byte{};
        require(must(reader.read_some(std::span(&byte, 1), 1s)) == 1 &&
                byte == std::byte{'x'}, "adopted endpoints exchanged data");
        require(must(reader.read_some(std::span(&byte, 1), 1s)) == 0, "EOF through adopted reader");
        require(must(child.wait(1s)).success(), "echo exit");
    });
    test("shutdown sends EOF and drains both saturated outputs", [] {
        constexpr std::size_t bytes = 1024 * 1024;
        auto child = must(cxxproc::spawn(cmd({"duplex", std::to_string(bytes)})));
        auto stopped = must(child.shutdown({.grace_period = 3s}));
        require(stopped.success() && stopped.stdout_bytes == bytes && stopped.stderr_bytes == bytes,
                "shutdown did not drain both streams before the child read EOF");
    });
    test("shutdown preserves the child on timeout unless force is enabled", [] {
        auto child = must(cxxproc::spawn(cmd({"ignore_exit", "10000"})));
        std::array<std::byte, 6> ready{};
        std::span<std::byte> rest = ready;
        while (!rest.empty()) {
            const auto count = must(child.stdout_pipe().read_some(rest, 2s));
            require(count != 0, "fixture exited before ready");
            rest = rest.subspan(count);
        }
        auto timeout = child.shutdown({.close_stdin = false, .grace_period = 0ms, .terminate_after = 10ms});
        require(!timeout && timeout.error().code == std::errc::timed_out, "shutdown timeout");
        require(child.stdin_pipe().valid() && !must(child.try_wait()), "shutdown changed ownership");
#ifdef _WIN32
        auto unsupported = child.interrupt();
        require(!unsupported && unsupported.error().code == std::errc::operation_not_supported,
                "console interrupt must report unsupported");
#endif
        auto forced = must(child.shutdown({.grace_period = 0ms, .terminate_after = 10ms, .force = true}));
        require(!forced.status.success() && must(child.try_wait()).has_value(), "forced child not reaped");
#ifndef _WIN32
        require(forced.status.signal == SIGKILL, "forced shutdown did not use SIGKILL");
#endif
    });
#ifndef _WIN32
    test("cooperative requests use SIGTERM and interrupt uses SIGINT", [] {
        auto exiting = must(cxxproc::spawn(cmd({"sleep", "10000"})));
        auto stopped = must(exiting.shutdown({.close_stdin = false, .grace_period = 0ms, .terminate_after = 2s}));
        require(stopped.status.signal == SIGTERM, "shutdown did not use SIGTERM");
        auto interrupted = must(cxxproc::spawn(cmd({"sleep", "10000"})));
        must(interrupted.interrupt());
        require(must(interrupted.wait(2s)).signal == SIGINT, "interrupt did not use SIGINT");
    });
#endif
    test("owned group closes descendant pipes when leader exits", [] {
        auto spec = cmd({"group_descendant", "1"});
        spec.process_group = cxxproc::group::new_group;
        auto stopped = must(cxxproc::run(spec, {.timeout = 3s, .post_exit_drain_timeout = 1s}));
        require(stopped.success() && !stopped.output_incomplete, "descendant kept process group output open");
    });
    test("group destruction and forced shutdown close descendant pipes", [] {
        for (bool force : {false, true}) {
            cxxproc::pipe_reader output;
            {
                auto spec = cmd({"group_descendant"});
                spec.process_group = cxxproc::group::new_group;
                auto child = must(cxxproc::spawn(spec));
#ifndef _WIN32
                require(::getpgid(static_cast<pid_t>(child.id())) == static_cast<pid_t>(child.id()),
                        "child is not a group leader");
#endif
                output = child.take_stdout();
                std::array<std::byte, 6> ready{};
                std::span<std::byte> rest = ready;
                while (!rest.empty()) {
                    const auto count = must(output.read_some(rest, 2s));
                    require(count != 0, "descendant did not start");
                    rest = rest.subspan(count);
                }
                if (force) {
                    auto stopped = must(child.shutdown({
                        .close_stdin = false, .grace_period = 0ms, .terminate_after = 20ms, .force = true}));
                    require(!stopped.status.success(), "live leader unexpectedly exited normally");
#ifndef _WIN32
                    require(stopped.status.signal == SIGKILL, "group did not escalate to SIGKILL");
#endif
                    require(must(output.read_some(ready, 2s)) == 0, "shutdown left descendant output open");
                }
            }
            std::byte byte{};
            require(must(output.read_some(std::span(&byte, 1), 2s)) == 0, "destruction left descendant output open");
        }
    });
    test("write_all validates timeout and handles saturated stdin", [] {
        auto child = must(cxxproc::spawn(cmd({"sleep", "5000"})));
        require(!child.stdin_pipe().write_all("x", -1ms), "negative write timeout accepted");
        const std::string input(2 * 1024 * 1024, 'W');
        auto blocked = child.stdin_pipe().write_all(input, 15ms);
        require(!blocked && blocked.error().code == std::errc::timed_out, "saturated input must respect deadline");
        must(child.terminate());
        (void)must(child.wait(1s));
    });
    test("wait timeout keeps process live and cached status stable", [] {
        auto child = must(cxxproc::spawn(cmd({"sleep", "200"})));
        require(!must(child.try_wait()).has_value(), "unexpected immediate exit");
        auto timed = child.wait(5ms);
        require(!timed && timed.error().code == std::errc::timed_out, "wait timeout");
        must(child.terminate());
        auto a = must(child.wait(2s));
        auto b = must(child.wait(2s));
        require(a.code == b.code && a.signal == b.signal, "cached status changed");
    });
    test("callback exceptions clean up the direct child", [] {
        auto child = must(cxxproc::spawn(cmd({"forever"})));
        const auto id = child.id();
        bool thrown = false;
        try {
            (void)child.communicate({.timeout=5s,
                .on_output=[](cxxproc::channel, std::span<const std::byte>) { throw std::runtime_error("callback sentinel"); }});
        } catch (const std::runtime_error& e) { thrown = std::string_view{e.what()} == "callback sentinel"; }
        require(thrown, "callback exception lost");
#ifndef _WIN32
        require_reaped(id);
#else
        (void)id;
#endif
    });
#ifndef _WIN32
    test("bounded post-exit drain when descendant retains a pipe", [] {
        const auto begin = std::chrono::steady_clock::now();
        auto r = must(cxxproc::run(cmd({"descendant"}), {.timeout=2s, .post_exit_drain_timeout=40ms}));
        require(r.reason == completion_reason::drain_timeout && r.output_incomplete, "descendant retention not detected");
        require(r.out == "parent exited\n", "post-exit bytes lost");
        require(std::chrono::steady_clock::now() - begin < 400ms, "drain deadline ignored");
    });
    test("unrelated non-CLOEXEC descriptor is not inherited", [] {
        const int fd = ::open("/dev/null", O_WRONLY);
        require(fd >= 0, "fixture fd open");
        struct closer { int fd; ~closer() { ::close(fd); } } owned{fd};
        require(must(cxxproc::run(cmd({"fd_check", std::to_string(fd)}))).success(), "descriptor leaked to child");
    });
    test("destructor and move assignment reap owned children", [] {
        std::uint64_t first = 0, second = 0;
        {
            auto a = must(cxxproc::spawn(cmd({"sleep", "5000"})));
            auto b = must(cxxproc::spawn(cmd({"sleep", "5000"})));
            first = a.id(); second = b.id();
            a = std::move(b);
            require(!b.valid() && a.id() == second, "move ownership");
            require_reaped(first);
        }
        require_reaped(second);
    });
    test("no fd growth after repeated spawn and completion", [] {
        auto count = [] { return std::distance(fs::directory_iterator{"/proc/self/fd"}, fs::directory_iterator{}); };
        const auto before = count();
        for (int i = 0; i < 25; ++i) require(must(cxxproc::run(cmd({"echo"}), {.input="abc"})).out == "abc", "repeat echo");
        require(count() == before, "file descriptor leak");
    });
#endif
    std::cout << passed << " passed; " << failed << " failed\n";
    return failed ? 1 : 0;
}
