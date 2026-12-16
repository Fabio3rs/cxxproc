#include <array>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <iostream>
#include <string>
#include <string_view>
#include <thread>

#ifdef _WIN32
#include <fcntl.h>
#include <io.h>
#else
#include <unistd.h>
#endif

namespace {
bool write_bytes(FILE* stream, const char* data, std::size_t size) {
    while (size) {
        const auto n = std::fwrite(data, 1, size, stream);
        if (n == 0) return false;
        data += n;
        size -= n;
    }
    return true;
}

bool repeat(FILE* stream, std::size_t size, char value) {
    std::array<char, 64 * 1024> data;
    data.fill(value);
    while (size) {
        auto n = std::min(size, data.size());
        if (!write_bytes(stream, data.data(), n)) return false;
        size -= n;
    }
    return std::fflush(stream) == 0;
}

int echo(bool count_only = false) {
    std::array<char, 64 * 1024> data;
    std::size_t total = 0;
    for (;;) {
        auto n = std::fread(data.data(), 1, data.size(), stdin);
        total += n;
        if (!count_only && !write_bytes(stdout, data.data(), n)) return 12;
        if (!n) break;
    }
    if (std::ferror(stdin)) return 13;
    if (count_only) std::printf("%zu\n", total);
    return std::fflush(stdout) == 0 ? 0 : 14;
}
}

int main(int argc, char** argv) {
#ifdef _WIN32
    _setmode(_fileno(stdin), _O_BINARY);
    _setmode(_fileno(stdout), _O_BINARY);
    _setmode(_fileno(stderr), _O_BINARY);
#endif
    if (argc < 2) return 2;
    const std::string_view mode = argv[1];
    const auto number = argc > 2 ? std::strtoull(argv[2], nullptr, 10) : 0ULL;
    if (mode == "echo") return echo();
    if (mode == "delayed_echo") {
        std::this_thread::sleep_for(std::chrono::milliseconds{number});
        return echo();
    }
    if (mode == "count") return echo(true);
    if (mode == "exit") return static_cast<int>(number);
    if (mode == "sleep") {
        std::fputs("ready\n", stdout);
        std::fflush(stdout);
        std::this_thread::sleep_for(std::chrono::milliseconds{number});
        return 0;
    }
    if (mode == "duplex") {
        // Deliberately fill BOTH output channels before reading any input.
        // A sequential write-then-read parent deadlocks on this fixture.
        if (!repeat(stdout, number, 'O')) return 10;
        if (!repeat(stderr, number, 'E')) return 11;
        return echo();
    }
    if (mode == "flood") {
        if (!repeat(stdout, number, 'O')) return 10;
        if (!repeat(stderr, number, 'E')) return 11;
        return 0;
    }
    if (mode == "forever") {
        while (repeat(stdout, 64 * 1024, 'O') && repeat(stderr, 64 * 1024, 'E')) {}
        return 0;
    }
    if (mode == "args") {
        for (int i = 2; i < argc; ++i) {
            std::printf("%zu:", std::strlen(argv[i]));
            std::fwrite(argv[i], 1, std::strlen(argv[i]), stdout);
            std::putchar('\n');
        }
        return 0;
    }
    if (mode == "env") {
        for (int i = 2; i < argc; ++i) {
            const auto* value = std::getenv(argv[i]);
            std::printf("%s=%s\n", argv[i], value ? value : "<absent>");
        }
        return 0;
    }
    if (mode == "cwd") {
        const auto path = std::filesystem::current_path().u8string();
        std::fwrite(path.data(), 1, path.size(), stdout);
        return 0;
    }
    if (mode == "lines") {
        std::string line;
        while (std::getline(std::cin, line)) {
            std::cout << "reply:" << line << '\n' << std::flush;
        }
        return 0;
    }
    if (mode == "close_stdin") {
        std::fclose(stdin);
        std::fputs("input closed\n", stdout);
        std::fflush(stdout);
        std::this_thread::sleep_for(std::chrono::milliseconds{100});
        return 0;
    }
#ifndef _WIN32
    if (mode == "descendant") {
        const auto child = ::fork();
        if (child == -1) return 20;
        if (child == 0) {
            std::this_thread::sleep_for(std::chrono::milliseconds{500});
            ::_exit(0);
        }
        std::fputs("parent exited\n", stdout);
        return 0;
    }
    if (mode == "fd_check") {
        const auto fd = static_cast<int>(number);
        const char byte = 'X';
        return ::write(fd, &byte, 1) == 1 ? 21 : 0;
    }
#endif
    return 3;
}
