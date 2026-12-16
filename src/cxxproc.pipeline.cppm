module;
#ifndef CXXPROC_IMPORT_STD
#include <algorithm>
#include <chrono>
#include <cstddef>
#include <exception>
#include <expected>
#include <optional>
#include <span>
#include <stop_token>
#include <string>
#include <string_view>
#include <system_error>
#include <thread>
#include <utility>
#include <vector>
#endif

export module cxxproc.pipeline;
#ifdef CXXPROC_IMPORT_STD
import std;
#endif
export import cxxproc;

export namespace cxxproc {

struct pipeline_stage {
    command cmd;
    bool capture_stderr = true;
};

struct pipeline_options {
    std::string_view input{};
    std::optional<milliseconds> timeout{};
    std::stop_token stop{};
    bool pipefail = false;
    std::size_t max_capture_bytes = 8 * 1024 * 1024;
};

struct pipeline_completion {
    std::vector<completion> stages;
    std::size_t status_stage = 0;
    completion_reason reason = completion_reason::exited;

    [[nodiscard]] bool success() const noexcept {
        return !stages.empty() && reason == completion_reason::exited &&
               stages[status_stage].status.success();
    }
};

result<pipeline_completion> pipeline(std::span<const pipeline_stage> stages,
                                    const pipeline_options& options = {}) {
    using clock = std::chrono::steady_clock;
    const auto start = clock::now();
    if (stages.empty() || (options.timeout && options.timeout->count() < 0))
        return std::unexpected(error{std::make_error_code(std::errc::invalid_argument), "pipeline options"});
    if (!options.input.empty() && stages.front().cmd.in.kind != redirect_kind::pipe)
        return std::unexpected(error{std::make_error_code(std::errc::invalid_argument),
                                     "pipeline input requires a first-stage stdin pipe"});
    for (std::size_t i = 0; i < stages.size(); ++i) {
        if ((i != 0 && stages[i].cmd.in.kind != redirect_kind::pipe) ||
            (i + 1 != stages.size() && stages[i].cmd.out.kind != redirect_kind::pipe))
            return std::unexpected(error{std::make_error_code(std::errc::invalid_argument),
                                         "pipeline link conflicts with standard stream redirection"});
    }

    std::optional<clock::time_point> deadline;
    if (options.timeout) {
        const auto maximum = std::chrono::duration_cast<milliseconds>(clock::time_point::max() - start);
        deadline = *options.timeout >= maximum ? clock::time_point::max() : start + *options.timeout;
    }

    std::vector<process> children;
    children.reserve(stages.size());
    native_pipe incoming;
    for (std::size_t i = 0; i < stages.size(); ++i) {
        if (options.stop.stop_requested())
            return std::unexpected(error{std::make_error_code(std::errc::operation_canceled), "pipeline spawn"});
        if (deadline && clock::now() >= *deadline)
            return std::unexpected(error{std::make_error_code(std::errc::timed_out), "pipeline spawn"});
        auto cmd = stages[i].cmd;
        if (i != 0) cmd.in = redirect::from_native(incoming.read_handle());
        native_pipe outgoing;
        if (i + 1 != stages.size()) {
            auto link = native_pipe::create();
            if (!link) return std::unexpected(std::move(link.error()));
            outgoing = std::move(*link);
            cmd.out = redirect::from_native(outgoing.write_handle());
        }
        auto child = spawn(cmd);
        if (!child) {
            auto failure = std::move(child.error());
            failure.operation = "pipeline stage " + std::to_string(i) + ": " + failure.operation;
            return std::unexpected(std::move(failure));
        }
        children.push_back(std::move(*child));
        outgoing.close_write();
        incoming = std::move(outgoing);
    }

    pipeline_completion done;
    done.stages.resize(stages.size());
    done.status_stage = stages.size() - 1;
    std::vector<std::optional<error>> failures(stages.size());
    std::vector<std::exception_ptr> exceptions(stages.size());
    std::stop_source stop;
    std::stop_callback cancel(options.stop, [&stop] { stop.request_stop(); });
    std::vector<std::jthread> workers;
    workers.reserve(stages.size() - 1);

    auto pump_stage = [&](std::size_t i) {
        try {
            std::optional<milliseconds> remaining;
            if (deadline)
                remaining = std::max(milliseconds{0}, std::chrono::ceil<milliseconds>(*deadline - clock::now()));
            auto stage = children[i].communicate({
                .input = i == 0 ? options.input : std::string_view{},
                .timeout = remaining,
                .stop = stop.get_token(),
                .capture_stdout = i + 1 == stages.size(),
                .capture_stderr = stages[i].capture_stderr,
                .max_capture_bytes = options.max_capture_bytes
            });
            if (stage) {
                done.stages[i] = std::move(*stage);
                const auto reason = done.stages[i].reason;
                if (reason != completion_reason::exited && reason != completion_reason::drain_timeout)
                    stop.request_stop();
            } else {
                failures[i] = std::move(stage.error());
                stop.request_stop();
            }
        } catch (...) {
            exceptions[i] = std::current_exception();
            stop.request_stop();
        }
    };

    try {
        for (std::size_t i = 0; i + 1 < stages.size(); ++i)
            workers.emplace_back(pump_stage, i);
    } catch (...) {
        stop.request_stop();
        throw;
    }
    pump_stage(stages.size() - 1);
    workers.clear();

    // A drain timeout or induced cancellation must not hide the error
    // that caused other stages to be stopped.
    const auto weight = [](completion_reason reason) {
        if (reason == completion_reason::exited) return 0;
        if (reason == completion_reason::drain_timeout) return 1;
        if (reason == completion_reason::cancelled) return 2;
        return 3;
    };


    for (std::size_t i = 0; i < stages.size(); ++i) {
        if (exceptions[i]) std::rethrow_exception(exceptions[i]);
        if (failures[i]) return std::unexpected(std::move(*failures[i]));
        const auto& stage = done.stages[i];
        if (options.pipefail && !stage.status.success()) done.status_stage = i;
        if (weight(stage.reason) > weight(done.reason)) done.reason = stage.reason;
    }
    return done;
}

} // namespace cxxproc
