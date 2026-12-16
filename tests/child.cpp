#include <algorithm>
#include <array>
#include <chrono>
#include <csignal>
#include <cstdio>
#include <cstdint>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <iostream>
#include <string>
#include <string_view>
#include <thread>
#include <vector>

#ifdef _WIN32
#include <fcntl.h>
#include <io.h>
#define WIN32_LEAN_AND_MEAN
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#else
#include <cerrno>
#include <fcntl.h>
#include <unistd.h>
#include <sys/ioctl.h>
#include <termios.h>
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

bool report_terminal() {
#ifdef _WIN32
    CONSOLE_SCREEN_BUFFER_INFO info{};
    if (!GetConsoleScreenBufferInfo(GetStdHandle(STD_OUTPUT_HANDLE), &info)) return false;
    std::printf("SIZE:%d,%d\n", info.srWindow.Right - info.srWindow.Left + 1,
                info.srWindow.Bottom - info.srWindow.Top + 1);
#else
    winsize size{};
    if (!::isatty(0) || !::isatty(1) || !::isatty(2) ||
        ::tcgetpgrp(0) != ::getpgrp() || ::getsid(0) != ::getpid() ||
        ::ioctl(0, TIOCGWINSZ, &size) != 0) return false;
    std::printf("SIZE:%u,%u\n", static_cast<unsigned>(size.ws_col), static_cast<unsigned>(size.ws_row));
#endif
    return std::fflush(stdout) == 0;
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
    if (mode == "terminal") {
        if (!report_terminal()) return 30;
        char line[64];
        if (!std::fgets(line, sizeof(line), stdin)) return 31;
        if (std::string_view(line).find("query") == std::string_view::npos) return 32;
        return report_terminal() ? 0 : 33;
    }
#ifndef _WIN32
    if (mode == "terminal_signal") {
        if (std::signal(SIGINT, SIG_DFL) == SIG_ERR || !report_terminal()) return 34;
        while (std::fgetc(stdin) != EOF) {}
        return 35;
    }
    if (mode == "terminal_raw") {
        termios mode{};
        if (::tcgetattr(0, &mode) < 0 || (mode.c_lflag & (ICANON | ECHO | ISIG))) return 36;
        const int byte = std::fgetc(stdin);
        if (byte == EOF) return 37;
        std::printf("RAW:%d\n", byte);
        return 0;
    }
#endif
    if (mode == "extra_channel") {
#ifdef _WIN32
        if (argc != 3) return 25;
        const char* value = std::getenv(argv[2]);
        if (!value) return 26;
        const auto handle = reinterpret_cast<HANDLE>(static_cast<std::uintptr_t>(std::strtoull(value, nullptr, 10)));
        DWORD written = 0;
        return WriteFile(handle, "X", 1, &written, nullptr) && written == 1 ? 0 : 27;
#else
        if (argc != 5) return 25;
        const int count = std::atoi(argv[4]) ? 2 : 1;
        const std::array descriptors{static_cast<int>(number), std::atoi(argv[4])};
        const int unrelated = std::atoi(argv[3]);
        if (::fcntl(unrelated, F_GETFD) != -1 || errno != EBADF) return 26;
        for (int i = 0; i < count; ++i) {
            char byte = 0;
            if (::read(descriptors[i], &byte, 1) != 1) return 27;
            byte += static_cast<char>(i + 1);
            if (::write(descriptors[i], &byte, 1) != 1) return 28;
        }
        return 0;
#endif
    }
    if (mode == "frame_server") {
        std::array<char, 255> data{};
        std::array<char, 2 * 255 + 4> replies{};
        for (;;) {
            const int length = std::fgetc(stdin);
            if (length == EOF) return std::feof(stdin) ? 0 : 40;
            if (length == 0) {
                // The final reply deliberately ends inside the delimiter.
                return write_bytes(stdout, "partial\xff", 8) && std::fflush(stdout) == 0 ? 41 : 42;
            }
            const auto size = static_cast<std::size_t>(length);
            if (std::fread(data.data(), 1, size, stdin) != size) return 43;
            std::copy_n(data.begin(), size, replies.begin());
            replies[size] = static_cast<char>(0xff);
            replies[size + 1] = static_cast<char>(0xfe);
            std::reverse_copy(data.begin(), data.begin() + size, replies.begin() + size + 2);
            replies[2 * size + 2] = static_cast<char>(0xff);
            replies[2 * size + 3] = static_cast<char>(0xfe);
            if (!write_bytes(stdout, replies.data(), 2 * size + 4) || std::fflush(stdout) != 0) return 44;
        }
    }
    if (mode == "frame_echo") {
        if (!number || number > 32 * 1024 * 1024) return 38;
        std::vector<char> frame(static_cast<std::size_t>(number));
        for (;;) {
            const auto count = std::fread(frame.data(), 1, frame.size(), stdin);
            if (count == 0 && std::feof(stdin)) return 0;
            if (count != frame.size() || !write_bytes(stdout, frame.data(), frame.size()) ||
                std::fflush(stdout) != 0) return 39;
        }
    }
    if (mode == "echo") return echo();
    if (mode == "delayed_echo") {
        std::this_thread::sleep_for(std::chrono::milliseconds{number});
        return echo();
    }
    if (mode == "count") return echo(true);
    if (mode == "exit") return static_cast<int>(number);
    if (mode == "sleep" || mode == "ignore_exit") {
#ifndef _WIN32
        if (mode == "ignore_exit" && std::signal(SIGTERM, SIG_IGN) == SIG_ERR) return 18;
#endif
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
        return 12;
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
    if (mode == "group_descendant") {
#ifdef _WIN32
        std::array<wchar_t, 32768> path{};
        const auto length = GetModuleFileNameW(nullptr, path.data(), static_cast<DWORD>(path.size()));
        if (!length || length == path.size()) return 22;
        std::wstring command = L"\"" + std::wstring(path.data(), length) + L"\" sleep 10000";
        STARTUPINFOW startup{};
        startup.cb = sizeof(startup);
        startup.dwFlags = STARTF_USESTDHANDLES;
        startup.hStdInput = GetStdHandle(STD_INPUT_HANDLE);
        startup.hStdOutput = GetStdHandle(STD_OUTPUT_HANDLE);
        startup.hStdError = GetStdHandle(STD_ERROR_HANDLE);
        PROCESS_INFORMATION info{};
        if (!CreateProcessW(path.data(), command.data(), nullptr, nullptr, TRUE, 0,
                            nullptr, nullptr, &startup, &info)) return 23;
        CloseHandle(info.hThread);
        CloseHandle(info.hProcess);
#else
        if (!number && std::signal(SIGTERM, SIG_IGN) == SIG_ERR) return 18;
        const auto descendant = ::fork();
        if (descendant < 0) return 20;
        if (descendant == 0) {
            if (::write(STDOUT_FILENO, "ready\n", 6) != 6) ::_exit(24);
            ::sleep(10);
            ::_exit(0);
        }
#endif
        if (number) return 0;
        // Keep the leader alive until the caller closes stdin or terminates it.
        while (std::fgetc(stdin) != EOF) {}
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
