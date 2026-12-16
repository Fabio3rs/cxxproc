#include <chrono>
#include <cstddef>
#include <exception>
#include <filesystem>
#include <iostream>
#include <stdexcept>
#include <stop_token>
#include <string>
#include <system_error>
#include <thread>
#include <utility>

import cxxproc.iostream;

namespace {

using namespace std::chrono_literals;

void check(bool condition, const char* message) {
    if (!condition) throw std::runtime_error(message);
}

template<class T>
T require(cxxproc::result<T> result) {
    if (!result) throw std::runtime_error(result.error().message());
    return std::move(*result);
}

void require(cxxproc::result<void> result) {
    if (!result) throw std::runtime_error(result.error().message());
}

cxxproc::process echo(const std::filesystem::path& child) {
    return require(cxxproc::spawn({
        .program = child, .args = {"echo"}, .err = cxxproc::redirect::null()
    }));
}

void formatted_and_flush(const std::filesystem::path& child) {
    auto process = echo(child);
    cxxproc::pipe_ostream input{process.take_stdin(), {.buffer_size = 64, .io_timeout = 3s}};
    cxxproc::pipe_istream output{process.take_stdout(), {.buffer_size = 3, .io_timeout = 3s}};
    check(!process.stdin_pipe().valid() && !process.stdout_pipe().valid(),
          "stream ownership must leave the process endpoints empty");

    input << "alpha\n" << "beta " << 42 << '\n';
    input.flush();
    check(input.good(), "explicit flush failed");
    require(input.close());
    check(!input.is_open(), "close must release stdin");

    char scratch[4]{};
    check(output.readsome(scratch, sizeof scratch) == 0,
          "readsome must not perform a native read on an empty buffer");
    check(output.peek() == 'a' && output.peek() == 'a', "peek consumed input");
    char first = '\0';
    output.get(first);
    check(first == 'a', "get after peek returned the wrong byte");
    output.unget();
    check(output.peek() == 'a', "putback within the buffer failed");

    std::string line;
    std::getline(output, line);
    check(line == "alpha", "getline across refills failed");
    std::getline(output, line);
    check(line == "beta 42", "formatted output changed");
    check(output.peek() == std::char_traits<char>::eof(), "EOF was not delivered");
    check(output.eof() && !output.bad() && !output.last_error(), "EOF must not be an I/O error");
    check(require(process.wait(3s)).success(), "echo failed");

    input.put('x');
    check(input.bad() && input.last_error(), "writing after close must fail even with a buffer");
}

void bulk_binary(const std::filesystem::path& child) {
    auto process = echo(child);
    std::string data(1024 * 1024 + 37, '\0');
    for (std::size_t i = 0; i < data.size(); ++i)
        data[i] = static_cast<char>(i % 256);
    std::exception_ptr writer_error;
    std::jthread writer([pipe = process.take_stdin(), &data, &writer_error]() mutable {
        try {
            cxxproc::pipe_ostream stream{std::move(pipe), {.buffer_size = 8192, .io_timeout = 3s}};
            stream.exceptions(std::ios::badbit);
            stream.write(data.data(), static_cast<std::streamsize>(data.size()));
            require(stream.finish());
        } catch (...) { writer_error = std::current_exception(); }
    });

    cxxproc::pipe_istream output{process.take_stdout(), {.buffer_size = 1024, .io_timeout = 3s}};
    std::string received(data.size(), '\0');
    output.read(received.data(), static_cast<std::streamsize>(received.size()));
    check(output.gcount() == static_cast<std::streamsize>(data.size()), "bulk read was short");
    check(output.good(), "exact-length bulk read should not set eofbit");
    check(received == data, "binary bytes were altered or dropped");
    output.unget();
    char last = '\0';
    output.get(last);
    check(last == data.back(), "putback after direct bulk read failed");
    check(output.peek() == std::char_traits<char>::eof(), "bulk read never reached EOF");
    writer.join();
    if (writer_error) std::rethrow_exception(writer_error);
    check(require(process.wait(3s)).success(), "bulk echo failed");
}

void interactive_flush(const std::filesystem::path& child) {
    auto process = require(cxxproc::spawn({
        .program = child, .args = {"lines"}, .err = cxxproc::redirect::null()
    }));
    cxxproc::pipe_ostream input{process.take_stdin(), {.buffer_size = 64, .io_timeout = 3s}};
    cxxproc::pipe_istream output{process.take_stdout(), {.buffer_size = 3, .io_timeout = 3s}};
    input << "ping\n" << std::flush;
    std::string line;
    std::getline(output, line);
    check(line == "reply:ping", "flush did not deliver an interactive request");
    check(input.is_open(), "flush must not close stdin");
    input << "again\n" << std::flush;
    std::getline(output, line);
    check(line == "reply:again", "second interactive request failed");
    require(input.finish());
    check(require(process.wait(3s)).success(), "interactive fixture failed");
}

void native_errors_are_not_eof() {
    cxxproc::pipe_istream input{cxxproc::pipe_reader{}};
    char ch = '\0';
    input.get(ch);
    check(input.bad() && !input.eof() && input.last_error(),
          "closed input must report badbit, not eofbit");
    input.clear();
    input.exceptions(std::ios::badbit);
    bool threw = false;
    try { input.get(ch); }
    catch (const std::system_error&) { threw = true; }
    check(threw, "badbit exception mask must rethrow the native system_error");

    cxxproc::pipe_ostream output{cxxproc::pipe_writer{}, {.buffer_size = 32}};
    output.put('x');
    check(output.bad() && output.last_error(), "invalid buffered output accepted a byte");
    check(!output.close(), "close forgot an earlier native write failure");

    cxxproc::pipe_ostream unbuffered{cxxproc::pipe_writer{}};
    unbuffered.exceptions(std::ios::badbit);
    threw = false;
    try { unbuffered.write("x", 1); }
    catch (const std::system_error&) { threw = true; }
    check(threw && unbuffered.bad(), "unbuffered native error must set badbit");
    // close is result-based even while badbit and its exception mask are set.
    check(!unbuffered.close(), "close hid an unbuffered error or respected the exception mask");
    unbuffered.clear();
    require(unbuffered.close()); // Acknowledged error history is not sticky state.

    cxxproc::pipe_ostream generic{cxxproc::pipe_writer{}};
    generic.setstate(std::ios::failbit);
    check(!generic.finish(), "finish ignored a failed state without a native error");
}

void no_implicit_destructor_flush(const std::filesystem::path& child) {
    auto process = echo(child);
    {
        cxxproc::pipe_ostream input{process.take_stdin(), {.buffer_size = 128}};
        input << "requires an explicit flush or finish";
    }
    cxxproc::pipe_istream output{process.take_stdout(), {.io_timeout = 3s}};
    check(output.peek() == std::char_traits<char>::eof(), "destructor performed an implicit flush");
    check(require(process.wait(3s)).success(), "child did not receive EOF on adapter destruction");
}

void timeout_is_an_error(const std::filesystem::path& child) {
    auto process = echo(child);
    cxxproc::pipe_istream output{process.take_stdout(), {.io_timeout = 30ms}};
    char ch = '\0';
    output.get(ch);
    check(output.bad() && !output.eof() && output.last_error(),
          "read timeout must be an I/O error, not EOF");
    process.close_stdin();
    check(require(process.wait(3s)).success(), "timeout test child failed");
}

void cancellation_is_an_error(const std::filesystem::path& child) {
    auto process = echo(child);
    std::stop_source source;
    source.request_stop();
    cxxproc::pipe_istream output{process.take_stdout(), {.stop = source.get_token()}};
    char ch = '\0';
    output.get(ch);
    check(output.bad() && !output.eof() && output.last_error(),
          "cancelled read must be an I/O error, not EOF");
    process.close_stdin();
    check(require(process.wait(3s)).success(), "cancel test child failed");
}

void broken_pipe(const std::filesystem::path& child) {
    auto process = require(cxxproc::spawn({
        .program = child, .args = {"exit", "0"},
        .out = cxxproc::redirect::null(), .err = cxxproc::redirect::null()
    }));
    check(require(process.wait(3s)).success(), "exit fixture failed");
    cxxproc::pipe_ostream input{process.take_stdin()};
    input.write("x", 1);
    check(input.bad() && input.last_error(), "broken pipe did not report an I/O error");
    check(!input.finish(), "finish hid the earlier broken pipe error");
}

} // namespace

int main(int argc, char** argv) {
    if (argc != 2) {
        std::cerr << "usage: iostream_tests /absolute/path/to/child_fixture\n";
        return 2;
    }
    try {
        const auto child = std::filesystem::absolute(argv[1]);
        formatted_and_flush(child);
        interactive_flush(child);
        bulk_binary(child);
        native_errors_are_not_eof();
        no_implicit_destructor_flush(child);
        timeout_is_an_error(child);
        cancellation_is_an_error(child);
        broken_pipe(child);
        std::cout << "iostream: 8 tests passed\n";
        return 0;
    } catch (const std::exception& e) {
        std::cerr << "iostream: " << e.what() << '\n';
        return 1;
    }
}
