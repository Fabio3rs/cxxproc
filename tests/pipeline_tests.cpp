#include <array>
#include <chrono>
#include <filesystem>
#include <iostream>
#include <stdexcept>
#include <stop_token>
#include <string>
#include <system_error>
#include <thread>
#include <utility>
#ifdef _WIN32
#define WIN32_LEAN_AND_MEAN
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#else
#include <cerrno>
#include <sys/wait.h>
#endif

import cxxproc.pipeline;

using namespace std::chrono_literals;

void require(bool condition, const char* message) {
    if (!condition) throw std::runtime_error(message);
}

template<class T>
T must(cxxproc::result<T> result) {
    if (!result) throw std::runtime_error(result.error().message());
    return std::move(*result);
}

std::size_t open_resource_count() {
#ifdef _WIN32
    DWORD count = 0;
    require(GetProcessHandleCount(GetCurrentProcess(), &count) != 0, "could not count Win32 handles");
    return count;
#else
    std::size_t count = 0;
    for (const auto& entry : std::filesystem::directory_iterator("/proc/self/fd")) {
        (void)entry;
        ++count;
    }
    return count;
#endif
}

int main(int argc, char** argv) try {
    if (argc != 2) return 2;
    const auto fixture = std::filesystem::absolute(argv[1]);

    const std::array stages{
        cxxproc::pipeline_stage{{.program = fixture, .args = {"duplex", "1048576"}}},
        cxxproc::pipeline_stage{.cmd = {.program = fixture, .args = {"delayed_echo", "20"}},
                                .capture_stderr = false},
        cxxproc::pipeline_stage{{.program = fixture, .args = {"echo"}}}
    };
    std::string payload(1024 * 1024 + 17, '\0');
    for (std::size_t i = 0; i < payload.size(); ++i)
        payload[i] = static_cast<char>(i % 256);
    const auto transferred = must(cxxproc::pipeline(stages, {.input = payload, .timeout = 5s}));
    require(transferred.success() && transferred.stages.size() == 3, "three-stage transfer");
    require(transferred.stages[0].err == std::string(1048576, 'E'), "upstream stderr capture");
    require(transferred.stages[1].err.empty(), "capture disabled");
    require(transferred.stages.back().out == std::string(1048576, 'O') + payload, "downstream bytes");

    const std::array short_reader{
        cxxproc::pipeline_stage{{.program = fixture, .args = {"forever"}}},
        cxxproc::pipeline_stage{{.program = fixture, .args = {"exit", "0"}}}
    };
    const auto last = must(cxxproc::pipeline(short_reader, {.timeout = 3s}));
    require(last.success() && last.status_stage == 1 && !last.stages.front().status.success(),
            "early consumer exit must unblock producer");
    const auto pipefail = must(cxxproc::pipeline(short_reader, {.timeout = 3s, .pipefail = true}));
    require(!pipefail.success() && pipefail.status_stage == 0, "pipefail selects failed stage");

    const std::array idle{
        cxxproc::pipeline_stage{{.program = fixture, .args = {"sleep", "10000"}}},
        cxxproc::pipeline_stage{{.program = fixture, .args = {"echo"}}}
    };
    const auto timed = must(cxxproc::pipeline(idle, {.timeout = 300ms}));
    require(timed.reason == cxxproc::completion_reason::timed_out, "global pipeline timeout");

    std::stop_source stop;
    std::jthread stopper([&] {
        std::this_thread::sleep_for(250ms);
        stop.request_stop();
    });
    const auto cancelled = must(cxxproc::pipeline(idle, {.timeout = 3s, .stop = stop.get_token()}));
    require(cancelled.reason == cxxproc::completion_reason::cancelled, "global pipeline stop");

    auto broken = idle;
    broken[1].cmd.program = fixture.parent_path() / "cxxproc-missing-pipeline-stage.exe";
    const auto resources_before = open_resource_count();
    for (int attempt = 0; attempt < 24; ++attempt) {
        const auto failed = cxxproc::pipeline(broken, {.timeout = 3s});
        require(!failed && failed.error().operation.starts_with("pipeline stage 1"),
                "partial startup failure did not identify its stage");
    }
    require(open_resource_count() == resources_before, "partial startup leaked pipe or process resources");
#ifndef _WIN32
    int status = 0;
    require(::waitpid(-1, &status, WNOHANG) == -1 && errno == ECHILD, "pipeline left child unreaped");
#endif
    return 0;
} catch (const std::exception& e) {
    std::cerr << e.what() << '\n';
    return 1;
}
