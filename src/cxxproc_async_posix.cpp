module;
#ifndef CXXPROC_IMPORT_STD
#include <chrono>
#include <cstddef>
#include <expected>
#include <functional>
#include <map>
#include <memory>
#include <optional>
#include <span>
#include <stop_token>
#include <string>
#include <system_error>
#include <utility>
#endif

#include <cerrno>
#include <climits>
#include <cstdint>
#include <sys/epoll.h>
#include <sys/eventfd.h>
#include <unistd.h>

module cxxproc.async;
#ifdef CXXPROC_IMPORT_STD
import std;
#endif

namespace cxxproc {
namespace {

using clock_type = std::chrono::steady_clock;
using failure = std::optional<error>;
using dispatch = std::move_only_function<bool(failure)>;

error from_errno(const char* operation, int code = errno) {
    return {{code, std::generic_category()}, operation};
}

struct fd_owner {
    int value = -1;
    ~fd_owner() { if (value >= 0) ::close(value); }
};

struct wake_loop {
    int fd;
    void operator()() const noexcept {
        const std::uint64_t one = 1;
        while (::write(fd, &one, sizeof(one)) < 0 && errno == EINTR) {}
        // EAGAIN means an unread notification already exists.
    }
};

using deadlines = std::multimap<clock_type::time_point, int>;

struct registration {
    std::uint32_t interest;
    dispatch complete;
    async_options options;
    std::optional<deadlines::iterator> timer;
    std::optional<std::stop_callback<wake_loop>> wake;

    registration(std::uint32_t events, dispatch callback, async_options settings, int fd)
        : interest(events), complete(std::move(callback)), options(std::move(settings)) {
        if (options.stop.stop_possible()) wake.emplace(options.stop, wake_loop{fd});
    }
};

template<class Call>
dispatch transfer(Call operation, std::move_only_function<void(result<std::size_t>)> callback) {
    return [operation, callback = std::move(callback)](failure stopped) mutable {
        if (stopped) {
            callback(std::unexpected(std::move(*stopped)));
        } else {
            auto transferred = operation();
            if (!transferred && transferred.error().code == std::errc::timed_out) return false;
            callback(std::move(transferred));
        }
        return true;
    };
}

} // namespace

struct async_loop::state {
    fd_owner epoll;
    fd_owner wake;
    deadlines timers;
    std::map<int, registration> pending;
    bool check_cancellation = false;

    result<void> add(int fd, std::uint32_t events, dispatch complete, async_options options) {
        if (fd < 0) return std::unexpected(from_errno("async handle", EBADF));
        auto [entry, inserted] = pending.try_emplace(fd, events, std::move(complete), options, wake.value);
        if (!inserted) return std::unexpected(from_errno("async handle already registered", EBUSY));
        try {
            if (options.deadline) entry->second.timer = timers.emplace(*options.deadline, fd);
        } catch (...) {
            pending.erase(entry);
            throw;
        }
        epoll_event event{};
        event.events = events;
        event.data.fd = fd;
        if (::epoll_ctl(epoll.value, EPOLL_CTL_ADD, fd, &event) == 0) return {};
        const int code = errno;
        remove(entry);
        return std::unexpected(from_errno("epoll_ctl add", code));
    }

    void remove(std::map<int, registration>::iterator entry) {
        if (entry->second.timer) timers.erase(*entry->second.timer);
        pending.erase(entry);
    }

    result<bool> deliver(std::map<int, registration>::iterator entry, failure stopped = {}) {
        const int fd = entry->first;
        // Extract before invoking user code. Deregister before try_wait(),
        // which can close the pidfd and allow its number to be reused.
        auto node = pending.extract(entry);
        if (node.mapped().timer) timers.erase(*node.mapped().timer);
        node.mapped().wake.reset();
        ::epoll_ctl(epoll.value, EPOLL_CTL_DEL, fd, nullptr);
        if (node.mapped().complete(std::move(stopped))) return true;
        const auto events = node.mapped().options;
        // A readiness notification can race with a no-progress result.
        // Re-register so no blocking read or write is required.
        // Transfer callbacks leave their callable intact in this case.
        auto added = add(fd, node.mapped().interest, std::move(node.mapped().complete), events);
        if (!added) return std::unexpected(std::move(added.error()));
        return false;
    }

    result<bool> drive(bool block) {
        while (!pending.empty()) {
            if (check_cancellation) {
                for (auto entry = pending.begin(); entry != pending.end(); ++entry)
                    if (entry->second.options.stop.stop_requested())
                        return deliver(entry, from_errno("async cancelled", ECANCELED));
                check_cancellation = false;
            }
            const auto now = clock_type::now();
            if (!timers.empty() && timers.begin()->first <= now)
                return deliver(pending.find(timers.begin()->second), from_errno("async deadline", ETIMEDOUT));
            int timeout = block ? -1 : 0;
            if (block && !timers.empty()) {
                const auto delay = std::chrono::ceil<milliseconds>(timers.begin()->first - now).count();
                timeout = delay > INT_MAX ? INT_MAX : static_cast<int>(delay);
            }
            epoll_event event{};
            const int count = ::epoll_wait(epoll.value, &event, 1, timeout);
            if (count == 0) {
                if (!block) return false;
                continue;
            }
            if (count < 0) {
                if (errno == EINTR) continue;
                return std::unexpected(from_errno("epoll_wait"));
            }
            if (event.data.fd == wake.value) {
                std::uint64_t notifications = 0;
                while (::read(wake.value, &notifications, sizeof(notifications)) < 0 && errno == EINTR) {}
                check_cancellation = true;
                continue;
            }
            auto entry = pending.find(event.data.fd);
            if (entry != pending.end()) {
                if (entry->second.options.stop.stop_requested())
                    return deliver(entry, from_errno("async cancelled", ECANCELED));
                if (entry->second.options.deadline && clock_type::now() >= *entry->second.options.deadline)
                    return deliver(entry, from_errno("async deadline", ETIMEDOUT));
                auto completed = deliver(entry);
                if (!completed || *completed) return completed;
            }
        }
        return false;
    }
};

async_loop::async_loop(std::unique_ptr<state> value) noexcept : state_(std::move(value)) {}
async_loop::async_loop(async_loop&&) noexcept = default;
async_loop& async_loop::operator=(async_loop&&) noexcept = default;
async_loop::~async_loop() = default;

result<async_loop> async_loop::create() {
    auto value = std::make_unique<state>();
    value->epoll.value = ::epoll_create1(EPOLL_CLOEXEC);
    if (value->epoll.value < 0) return std::unexpected(from_errno("epoll_create1"));
    value->wake.value = ::eventfd(0, EFD_CLOEXEC | EFD_NONBLOCK);
    if (value->wake.value < 0) return std::unexpected(from_errno("eventfd"));
    epoll_event event{};
    event.events = EPOLLIN;
    event.data.fd = value->wake.value;
    if (::epoll_ctl(value->epoll.value, EPOLL_CTL_ADD, value->wake.value, &event) < 0)
        return std::unexpected(from_errno("epoll_ctl wakeup"));
    return async_loop(std::move(value));
}

result<void> async_loop::async_read_some(pipe_reader& reader, std::span<std::byte> bytes,
    std::move_only_function<void(result<std::size_t>)> callback, async_options options) {
    if (!state_ || !callback || bytes.empty())
        return std::unexpected(from_errno("async_read_some arguments", EINVAL));
    return state_->add(reader.native_handle(), EPOLLIN,
        transfer([&reader, bytes] { return reader.read_some(bytes, milliseconds{0}); }, std::move(callback)),
        std::move(options));
}

result<void> async_loop::async_write_some(pipe_writer& writer, std::span<const std::byte> bytes,
    std::move_only_function<void(result<std::size_t>)> callback, async_options options) {
    if (!state_ || !callback || bytes.empty())
        return std::unexpected(from_errno("async_write_some arguments", EINVAL));
    return state_->add(writer.native_handle(), EPOLLOUT,
        transfer([&writer, bytes] { return writer.write_some(bytes, milliseconds{0}); }, std::move(callback)),
        std::move(options));
}

result<void> async_loop::async_wait(process& child,
    std::move_only_function<void(result<exit_status>)> callback, async_options options) {
    if (!state_ || !callback || !child.valid())
        return std::unexpected(from_errno("async_wait arguments", EINVAL));
    if (child.native_handle() < 0) return std::unexpected(from_errno("async_wait requires pidfd", ENOTSUP));
    return state_->add(child.native_handle(), EPOLLIN,
        [&child, callback = std::move(callback)](failure stopped) mutable {
            if (stopped) {
                callback(std::unexpected(std::move(*stopped)));
                return true;
            }
            auto status = child.try_wait();
            if (status && !*status) return false;
            if (status) callback(**status);
            else callback(std::unexpected(std::move(status.error())));
            return true;
        }, std::move(options));
}

result<bool> async_loop::run_one() {
    if (!state_) return std::unexpected(from_errno("async loop", EINVAL));
    return state_->drive(true);
}

result<bool> async_loop::poll_one() {
    if (!state_) return std::unexpected(from_errno("async loop", EINVAL));
    return state_->drive(false);
}

native_handle_type async_loop::native_handle() const noexcept {
    return state_ ? state_->epoll.value : invalid_native_handle;
}

std::optional<clock_type::time_point> async_loop::next_deadline() const {
    if (!state_ || state_->timers.empty()) return {};
    return state_->timers.begin()->first;
}

} // namespace cxxproc
