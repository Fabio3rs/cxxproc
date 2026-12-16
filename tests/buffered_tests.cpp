#include <algorithm>
#include <array>
#include <chrono>
#include <cstddef>
#include <filesystem>
#include <iostream>
#include <span>
#include <stdexcept>
#include <stop_token>
#include <string>
#include <string_view>
#include <system_error>
#include <utility>

import cxxproc.buffered;

using namespace std::chrono_literals;

void require(bool condition, const char* message) {
    if (!condition) throw std::runtime_error(message);
}

template<class T>
T must(cxxproc::result<T>&& result) {
    if (!result) throw std::runtime_error(result.error().message());
    return std::move(*result);
}

std::string_view text(std::span<const std::byte> bytes) {
    return {reinterpret_cast<const char*>(bytes.data()), bytes.size()};
}

int main(int argc, char** argv) try {
    if (argc != 2) return 2;
    const auto program = std::filesystem::absolute(argv[1]);
    const cxxproc::buffered_read_options bounded{.timeout = 2s};
    auto child = must(cxxproc::spawn({.program = program, .args = {"echo"}}));
    cxxproc::buffered_reader reader(child.take_stdout(), 2);
    constexpr char payload_bytes[] = "x\0aaaaabNEXT\nend";
    const std::string_view payload(payload_bytes, sizeof(payload_bytes) - 1);
    const auto sent = child.stdin_pipe().write_all(payload, 2s);
    require(sent.has_value(), "write payload");
    child.close_stdin();

    const auto first = must(reader.read_until("aaaab", 10, bounded));
    require(first.delimiter_found && text(first.bytes) == std::string_view("x\0a", 3),
            "binary payload and overlapping fragmented delimiter");
    const auto limited = reader.read_line(3, bounded);
    require(!limited && limited.error().code == std::errc::message_size &&
            text(reader.peek()).starts_with("NEX"), "limit retains prefix");
    const auto line = must(reader.read_line(5, bounded));
    require(line.delimiter_found && text(line.bytes) == "NEXT", "retry retained bytes");
    std::array<std::byte, 4> exact{};
    require(!must(reader.read_exactly(exact, bounded)) && text(reader.peek()) == "end",
            "incomplete exact read preserves partial bytes");
    require(text(must(reader.read_all(3, bounded))) == "end", "exact limit at EOF");
    require(must(reader.read_some(exact, bounded)) == 0, "EOF");
    require(must(child.wait(2s)).success(), "echo exit");

    auto idle = must(cxxproc::spawn({.program = program, .args = {"echo"}}));
    cxxproc::buffered_reader pending(idle.take_stdout());
    auto timeout = pending.read_line(128, {.timeout = 15ms});
    require(!timeout && timeout.error().code == std::errc::timed_out, "idle deadline");
    std::stop_source stop;
    stop.request_stop();
    auto cancelled = pending.read_line(128, {.stop = stop.get_token()});
    require(!cancelled && cancelled.error().code == std::errc::operation_canceled, "cancelled read");
    require(idle.stdin_pipe().write_all("tail", 2s).has_value(), "unterminated line");
    idle.close_stdin();
    const auto tail = must(pending.read_line(128, bounded));
    require(!tail.delimiter_found && text(tail.bytes) == "tail", "EOF before delimiter");
    require(must(idle.wait(2s)).success(), "idle child exit");
    auto interactive = must(cxxproc::spawn({.program = program, .args = {"lines"}}));
    cxxproc::buffered_reader partial(interactive.take_stdout(), 2);
    require(interactive.stdin_pipe().write_all("one\n", 2s).has_value(), "write first line");
    std::array<std::byte, 1> ready{};
    require(must(partial.read_exactly(ready, bounded)) && ready.front() == std::byte{'r'}, "first line ready");
    const auto expired = partial.read_until("missing", 128, {.timeout = 100ms});
    require(!expired && expired.error().code == std::errc::timed_out && text(partial.peek()) == "eply:one\n",
            "an expired read must retain its prefix");
    const auto recovered = must(partial.read_line(128, {.timeout = 0ms}));
    require(recovered.delimiter_found && text(recovered.bytes) == "eply:one", "zero-timeout buffered retry");
    interactive.close_stdin();
    require(must(interactive.wait(2s)).success(), "interactive child exit");

    auto server = must(cxxproc::spawn({.program = program, .args = {"frame_server"}}));
    cxxproc::buffered_reader replies(server.take_stdout(), 31);
    const std::string_view delimiter("\xff\xfe", 2);
    std::string request;
    request.reserve(256);
    for (std::size_t message = 0; message < 4096; ++message) {
        const auto size = 1 + message % 255;
        request.resize(size + 1);
        request.front() = static_cast<char>(size);
        for (std::size_t index = 0; index < size; ++index)
            request[index + 1] = static_cast<char>((message + index) % 128);
        require(server.stdin_pipe().write_all(request, 2s).has_value(), "variable request write");
        const auto expected = std::string_view(request).substr(1);
        const auto forward = must(replies.read_until(delimiter, 257, bounded));
        require(forward.delimiter_found && text(forward.bytes) == expected, "first reply corrupt");
        const auto reverse = must(replies.read_until(delimiter, 257, bounded));
        require(reverse.delimiter_found && std::equal(expected.rbegin(), expected.rend(), text(reverse.bytes).begin(), text(reverse.bytes).end()),
                "coalesced second reply corrupt");
    }
    require(server.stdin_pipe().write_all(std::string_view("\0", 1), 2s).has_value(), "final request write");
    const auto truncated = must(replies.read_until(delimiter, 257, bounded));
    require(!truncated.delimiter_found && text(truncated.bytes) == std::string_view("partial\xff", 8),
            "unexpected child exit must preserve a fragmented delimiter");
    require(must(server.wait(2s)).code == 41, "unexpected exit status was lost");
    return 0;
} catch (const std::exception& e) {
    std::cerr << e.what() << '\n';
    return 1;
}
