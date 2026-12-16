#include <array>
#include <chrono>
#include <csignal>
#include <cstddef>
#include <expected>
#include <filesystem>
#include <iostream>
#include <stdexcept>
#include <string>
#include <string_view>
#include <system_error>
#include <utility>

#ifdef _WIN32
#define WIN32_LEAN_AND_MEAN
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#endif

import cxxproc.pty;

using namespace std::chrono_literals;

void require(bool condition, const char* message) {
    if (!condition) throw std::runtime_error(message);
}

template<class T>
T must(cxxproc::result<T>&& result) {
    if (!result) throw std::runtime_error(result.error().message());
    return std::move(*result);
}

void must(cxxproc::result<void>&& result) {
    if (!result) throw std::runtime_error(result.error().message());
}

std::string read_through(cxxproc::terminal& terminal, std::string_view marker) {
    std::string captured;
    std::array<std::byte, 256> buffer{};
    const auto deadline = std::chrono::steady_clock::now() + 5s;
    while (!captured.contains(marker)) {
        const auto remaining = std::chrono::ceil<cxxproc::milliseconds>(deadline - std::chrono::steady_clock::now());
        if (remaining.count() <= 0 || captured.size() > 64 * 1024)
            throw std::runtime_error("terminal marker missing: " + std::string(marker) + " in " + captured);
        auto result = terminal.read_some(buffer, remaining);
        if (!result || *result == 0)
            throw std::runtime_error("terminal output ended before " + std::string(marker) + ": " +
                                     (result ? captured : result.error().message()));
        captured.append(reinterpret_cast<const char*>(buffer.data()), *result);
    }
    return captured;
}

int main(int argc, char** argv) try {
    if (argc != 2) return 2;
    const auto program = std::filesystem::absolute(argv[1]);
    const auto invalid = cxxproc::spawn_pty({.program = program}, {.columns = 0});
    require(!invalid && invalid.error().code == std::errc::invalid_argument, "invalid dimensions");
    auto opened = cxxproc::spawn_pty({.program = program, .args = {"terminal"}},
                                     {.columns = 96, .rows = 31});
    if (!opened && opened.error().code == std::errc::operation_not_supported) {
        std::cout << opened.error().message() << '\n';
        return 77;
    }
    auto terminal = must(std::move(opened));
#ifdef _WIN32
    try {
        read_through(terminal, "SIZE:96,31");
    } catch (const std::exception&) {
        // Wine bug 58967 leaves the child's standard handles unattached to
        // the pseudoconsole. Exit 30 is the fixture's failed console query.
        const auto status = terminal.wait(0ms);
        const auto ntdll = GetModuleHandleW(L"ntdll.dll");
        if (ntdll && GetProcAddress(ntdll, "wine_get_version") && status && status->code == 30) {
            std::cout << "Wine ConPTY did not attach the child standard handles (bug 58967)\n";
            return 77;
        }
        if (status) std::cerr << "Terminal fixture exit code " << status->code << '\n';
        throw;
    }
#else
    read_through(terminal, "SIZE:96,31");
#endif
    must(terminal.resize(88, 27));
#ifdef _WIN32
    must(terminal.write_all("query\r", 2s));
#else
    must(terminal.write_all("query\n", 2s));
#endif
    read_through(terminal, "SIZE:88,27");
    require(must(terminal.wait(2s)).success(), "terminal child exit");
#ifndef _WIN32
    std::array<std::byte, 256> remaining{};
    while (must(terminal.read_some(remaining, 2s))) {}
    require(must(terminal.read_some(remaining, 2s)) == 0, "terminal EOF");
    auto signals = must(cxxproc::spawn_pty({.program = program, .args = {"terminal_signal"}}));
    read_through(signals, "SIZE:80,24");
    must(signals.write_all("\x03", 2s));
    require(must(signals.wait(2s)).signal == SIGINT, "terminal-generated SIGINT");
    auto raw = must(cxxproc::spawn_pty({.program = program, .args = {"terminal_raw"}}, {.raw = true}));
    must(raw.write_all("x", 2s));
    require(read_through(raw, "RAW:120\n") == "RAW:120\n", "raw terminal mode or unexpected echo");
    require(must(raw.wait(2s)).success(), "raw child exit");
#endif
    return 0;
} catch (const std::exception& e) {
    std::cerr << e.what() << '\n';
    return 1;
}
