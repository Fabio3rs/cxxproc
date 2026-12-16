module;
#ifndef CXXPROC_IMPORT_STD
#include <chrono>
#include <cstddef>
#include <expected>
#include <functional>
#include <memory>
#include <optional>
#include <span>
#include <stop_token>
#endif

export module cxxproc.async;
#ifdef CXXPROC_IMPORT_STD
import std;
#endif
export import cxxproc;

export namespace cxxproc {

struct async_options {
    std::optional<std::chrono::steady_clock::time_point> deadline{};
    std::stop_token stop{};
};

// Experimental Linux reactor. The caller owns the thread and drives dispatch.
class async_loop {
    struct state;
    std::unique_ptr<state> state_;
    explicit async_loop(std::unique_ptr<state>) noexcept;
public:
    static result<async_loop> create();
    async_loop(async_loop&&) noexcept;
    async_loop& operator=(async_loop&&) noexcept;
    ~async_loop();

    // Endpoint/process and buffer are borrowed through completion or loop
    // destruction. One pending operation per native handle.
    result<void> async_read_some(pipe_reader&, std::span<std::byte>,
                                std::move_only_function<void(result<std::size_t>)>, async_options = {});
    result<void> async_write_some(pipe_writer&, std::span<const std::byte>,
                                 std::move_only_function<void(result<std::size_t>)>, async_options = {});
    result<void> async_wait(process&, std::move_only_function<void(result<exit_status>)>, async_options = {});

    // Dispatches one completion. False means no work remains for run_one(),
    // or nothing is ready for poll_one(). Callbacks run on the driving thread.
    result<bool> run_one();
    result<bool> poll_one();
    [[nodiscard]] std::optional<std::chrono::steady_clock::time_point> next_deadline() const;
    [[nodiscard]] native_handle_type native_handle() const noexcept;
};

} // namespace cxxproc
