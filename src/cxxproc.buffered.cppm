module;
#ifndef CXXPROC_IMPORT_STD
#include <algorithm>
#include <chrono>
#include <cstddef>
#include <expected>
#include <optional>
#include <span>
#include <stop_token>
#include <string>
#include <string_view>
#include <system_error>
#include <utility>
#include <vector>
#endif
export module cxxproc.buffered;
#ifdef CXXPROC_IMPORT_STD
import std;
#endif
export import cxxproc;

export namespace cxxproc {

struct buffered_read_options {
    std::optional<milliseconds> timeout{};
    std::stop_token stop{};
};

struct delimited_read {
    std::span<const std::byte> bytes;
    bool delimiter_found;
};

class buffered_reader {
    using clock = std::chrono::steady_clock;
    pipe_reader input_;
    std::vector<std::byte> storage_;
    std::vector<std::size_t> prefix_;
    std::size_t first_ = 0;
    std::size_t last_ = 0;
    std::size_t chunk_;
    bool eof_ = false;

    static std::unexpected<error> fail(std::errc code, const char* operation) {
        return std::unexpected(error{std::make_error_code(code), operation});
    }

    struct operation {
        buffered_read_options options;
        std::optional<clock::time_point> deadline;
        bool attempted = false;

        explicit operation(buffered_read_options options_) : options(options_) {
            if (!options.timeout || options.timeout->count() < 0) return;
            const auto now = clock::now();
            const auto maximum = std::chrono::duration_cast<milliseconds>(clock::time_point::max() - now);
            deadline = *options.timeout >= maximum ? clock::time_point::max() : now + *options.timeout;
        }

        result<void> check() const {
            if (options.timeout && options.timeout->count() < 0)
                return fail(std::errc::invalid_argument, "buffered read timeout");
            if (options.stop.stop_requested())
                return fail(std::errc::operation_canceled, "buffered read");
            if (deadline && options.timeout->count() > 0 && clock::now() >= *deadline)
                return fail(std::errc::timed_out, "buffered read");
            return {};
        }
    };

    result<void> fill(operation& op, std::size_t budget) {
        if (auto checked = op.check(); !checked) return checked;
        if (op.attempted && op.options.timeout == milliseconds{0})
            return fail(std::errc::timed_out, "buffered read");
        const auto count = std::min(chunk_, budget);
        if (storage_.size() - last_ < count) {
            const auto unread = available();
            // Compact when doing so frees enough space without repeatedly
            // shifting a large live suffix for a small amount of free space.
            if (first_ >= unread) {
                std::move(storage_.begin() + first_, storage_.begin() + last_, storage_.begin());
                first_ = 0;
                last_ = unread;
            }
            if (count > storage_.max_size() - last_)
                return fail(std::errc::value_too_large, "buffered read storage");
            if (storage_.size() - last_ < count) {
                const auto growth = std::min(storage_.size(), storage_.max_size() - storage_.size());
                storage_.resize(std::max(last_ + count, storage_.size() + growth));
            }
        }
        if (auto checked = op.check(); !checked) return checked;
        std::optional<milliseconds> remaining;
        if (op.deadline)
            remaining = std::max(milliseconds{0}, std::chrono::ceil<milliseconds>(*op.deadline - clock::now()));
        op.attempted = true;
        auto read = input_.read_some(std::span(storage_).subspan(last_, count), remaining, op.options.stop);
        if (!read) return std::unexpected(std::move(read.error()));
        last_ += *read;
        eof_ = *read == 0;
        return op.check();
    }

public:
    explicit buffered_reader(pipe_reader input, std::size_t chunk_size = 8192)
        : input_(std::move(input)), chunk_(std::max(std::size_t{1}, chunk_size)) {}
    buffered_reader(buffered_reader&& other) noexcept
        : input_(std::move(other.input_)), storage_(std::move(other.storage_)),
          prefix_(std::move(other.prefix_)), first_(std::exchange(other.first_, 0)),
          last_(std::exchange(other.last_, 0)), chunk_(other.chunk_),
          eof_(std::exchange(other.eof_, true)) {}
    buffered_reader& operator=(buffered_reader&& other) noexcept {
        if (this != &other) {
            input_ = std::move(other.input_);
            storage_ = std::move(other.storage_);
            prefix_ = std::move(other.prefix_);
            first_ = std::exchange(other.first_, 0);
            last_ = std::exchange(other.last_, 0);
            chunk_ = other.chunk_;
            eof_ = std::exchange(other.eof_, true);
        }
        return *this;
    }

    [[nodiscard]] std::size_t available() const noexcept { return last_ - first_; }
    [[nodiscard]] std::span<const std::byte> peek() const noexcept {
        return std::span(storage_).subspan(first_, available());
    }
    void consume(std::size_t count) noexcept {
        first_ += std::min(count, available());
        if (first_ == last_) first_ = last_ = 0;
    }

    result<std::size_t> read_some(std::span<std::byte> output, buffered_read_options options = {}) {
        operation op(options);
        if (auto checked = op.check(); !checked) return std::unexpected(std::move(checked.error()));
        if (output.empty()) return 0;
        if (available() == 0 && !eof_) {
            if (auto filled = fill(op, chunk_); !filled) return std::unexpected(std::move(filled.error()));
        }
        const auto count = std::min(output.size(), available());
        std::ranges::copy(peek().first(count), output.begin());
        consume(count);
        return count;
    }

    result<bool> read_exactly(std::span<std::byte> output, buffered_read_options options = {}) {
        operation op(options);
        if (auto checked = op.check(); !checked) return std::unexpected(std::move(checked.error()));
        while (available() < output.size() && !eof_) {
            if (auto filled = fill(op, output.size() - available()); !filled)
                return std::unexpected(std::move(filled.error()));
        }
        if (available() < output.size()) return false;
        std::ranges::copy(peek().first(output.size()), output.begin());
        consume(output.size());
        return true;
    }

    result<delimited_read> read_until(std::span<const std::byte> delimiter,
                                     std::size_t max_bytes, buffered_read_options options = {}) {
        operation op(options);
        if (auto checked = op.check(); !checked) return std::unexpected(std::move(checked.error()));
        if (delimiter.empty()) return fail(std::errc::invalid_argument, "empty delimiter");
        if (delimiter.size() > max_bytes)
            return fail(std::errc::message_size, "delimiter exceeds read limit");

        prefix_.resize(delimiter.size());
        prefix_[0] = 0;
        for (std::size_t i = 1, matched = 0; i < delimiter.size(); ++i) {
            if (i % 4096 == 0) {
                if (auto checked = op.check(); !checked) return std::unexpected(std::move(checked.error()));
            }
            while (matched && delimiter[i] != delimiter[matched]) matched = prefix_[matched - 1];
            if (delimiter[i] == delimiter[matched]) ++matched;
            prefix_[i] = matched;
        }

        std::size_t scanned = 0;
        std::size_t matched = 0;
        for (;;) {
            if (auto checked = op.check(); !checked) return std::unexpected(std::move(checked.error()));
            const auto bytes = peek();
            const auto end = std::min(bytes.size(), max_bytes);
            while (scanned < end) {
                if (scanned != 0 && scanned % 4096 == 0) {
                    if (auto checked = op.check(); !checked) return std::unexpected(std::move(checked.error()));
                }
                const auto byte = bytes[scanned++];
                while (matched && byte != delimiter[matched]) matched = prefix_[matched - 1];
                if (byte == delimiter[matched]) ++matched;
                if (matched == delimiter.size()) {
                    const auto payload = bytes.first(scanned - matched);
                    consume(scanned);
                    return delimited_read{payload, true};
                }
            }
            if (scanned == max_bytes)
                return fail(std::errc::message_size, "delimiter not found within read limit");
            if (eof_) {
                consume(scanned);
                return delimited_read{bytes, false};
            }
            if (auto filled = fill(op, max_bytes - scanned); !filled)
                return std::unexpected(std::move(filled.error()));
        }
    }

    result<delimited_read> read_until(std::string_view delimiter,
                                     std::size_t max_bytes, buffered_read_options options = {}) {
        return read_until(std::as_bytes(std::span(delimiter)), max_bytes, options);
    }

    result<delimited_read> read_line(std::size_t max_bytes, buffered_read_options options = {}) {
        return read_until("\n", max_bytes, options);
    }

    result<std::span<const std::byte>> read_all(std::size_t max_bytes, buffered_read_options options = {}) {
        operation op(options);
        if (auto checked = op.check(); !checked) return std::unexpected(std::move(checked.error()));
        while (!eof_ && available() <= max_bytes) {
            // One extra byte distinguishes exact fit at EOF from overflow.
            const auto room = max_bytes - available();
            if (auto filled = fill(op, room < chunk_ ? room + 1 : chunk_); !filled)
                return std::unexpected(std::move(filled.error()));
        }
        if (available() > max_bytes) return fail(std::errc::message_size, "read_all limit");
        const auto bytes = peek();
        consume(bytes.size());
        return bytes;
    }
};

} // namespace cxxproc
