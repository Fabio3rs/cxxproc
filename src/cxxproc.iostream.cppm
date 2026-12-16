module;
#ifndef CXXPROC_IMPORT_STD
#include <algorithm>
#include <cstddef>
#include <cstring>
#include <expected>
#include <ios>
#include <istream>
#include <limits>
#include <optional>
#include <ostream>
#include <span>
#include <stdexcept>
#include <stop_token>
#include <streambuf>
#include <system_error>
#include <utility>
#include <vector>
#endif

export module cxxproc.iostream;
#ifdef CXXPROC_IMPORT_STD
import std;
#endif
export import cxxproc;

export namespace cxxproc {

struct input_stream_options {
    std::size_t buffer_size = 8192;
    // Timeout for each native read, not for a whole formatted extraction.
    std::optional<milliseconds> io_timeout{};
    std::stop_token stop{};
};

struct output_stream_options {
    // Zero avoids unsent user-space bytes when the wrapper is destroyed.
    std::size_t buffer_size = 0;
    // Timeout for each native write, not for a whole formatted insertion.
    std::optional<milliseconds> io_timeout{};
    std::stop_token stop{};
};

} // namespace cxxproc

namespace cxxproc::detail {

// The get/put pointers held by std::streambuf point into these objects.
// Deliberately nonmovable; transferring a pipe happens at construction.
class input_buffer final : public std::streambuf {
    pipe_reader pipe_;
    input_stream_options options_;
    // One extra byte preserves a one-character putback across refills.
    std::vector<char> buffer_;
    std::optional<error> last_error_;
    bool eof_ = false;

    static std::size_t checked_size(std::size_t size) {
        if (size == 0 || size >= static_cast<std::size_t>(std::numeric_limits<int>::max()))
            throw std::invalid_argument("input buffer size must be in [1, INT_MAX)");
        return size + 1;
    }

    [[noreturn]] void fail(error e) {
        last_error_ = std::move(e);
        throw std::system_error(last_error_->code, last_error_->operation);
    }

    std::size_t read(char* destination, std::size_t count) {
        auto result = pipe_.read_some(
            std::as_writable_bytes(std::span{destination, count}),
            options_.io_timeout, options_.stop);
        if (!result) fail(std::move(result.error()));
        if (*result == 0) eof_ = true;
        return *result;
    }

protected:
    int_type underflow() override {
        if (gptr() < egptr()) return traits_type::to_int_type(*gptr());
        if (eof_) return traits_type::eof();

        bool backup = gptr() != eback();
        if (backup) buffer_[0] = gptr()[-1];
        const auto count = read(buffer_.data() + 1, options_.buffer_size);
        setg(buffer_.data() + (backup ? 0 : 1), buffer_.data() + 1,
             buffer_.data() + 1 + count);
        return count ? traits_type::to_int_type(*gptr()) : traits_type::eof();
    }

    std::streamsize xsgetn(char* destination, std::streamsize count) override {
        if (count <= 0) return 0;
        std::streamsize copied = 0;
        while (copied < count) {
            const auto available = static_cast<std::streamsize>(egptr() - gptr());
            if (available != 0) {
                const auto n = std::min(available, count - copied);
                std::memcpy(destination + copied, gptr(), static_cast<std::size_t>(n));
                gbump(static_cast<int>(n));
                copied += n;
                continue;
            }
            if (eof_) break;
            const auto remaining = static_cast<std::size_t>(count - copied);
            if (remaining >= options_.buffer_size) {
                // Bulk reads bypass the extra userspace copy. Retain the last
                // byte so unget() still works after a direct read.
                const auto n = read(destination + copied, remaining);
                if (n == 0) break;
                copied += static_cast<std::streamsize>(n);
                buffer_[0] = destination[copied - 1];
                setg(buffer_.data(), buffer_.data() + 1, buffer_.data() + 1);
            } else if (traits_type::eq_int_type(underflow(), traits_type::eof())) {
                break;
            }
        }
        return copied;
    }

    // in_avail() already reports bytes in the get area. An empty get area
    // reports zero; readsome() never polls or blocks waiting for native data.
    std::streamsize showmanyc() override { return eof_ ? -1 : 0; }

public:
    explicit input_buffer(pipe_reader pipe, input_stream_options options)
        : pipe_(std::move(pipe)), options_(std::move(options)),
          buffer_(checked_size(options_.buffer_size)) {
        setg(buffer_.data() + 1, buffer_.data() + 1, buffer_.data() + 1);
    }
    ~input_buffer() override;
    input_buffer(const input_buffer&) = delete;
    input_buffer& operator=(const input_buffer&) = delete;
    input_buffer(input_buffer&&) = delete;
    input_buffer& operator=(input_buffer&&) = delete;

    const std::optional<error>& last_error() const noexcept { return last_error_; }
    bool is_open() const noexcept { return pipe_.valid(); }
    void close() noexcept {
        setg(buffer_.data() + 1, buffer_.data() + 1, buffer_.data() + 1);
        eof_ = false;
        pipe_.close();
    }
};

class output_buffer final : public std::streambuf {
    pipe_writer pipe_;
    output_stream_options options_;
    std::vector<char> buffer_;
    std::optional<error> last_error_;

    static std::size_t checked_size(std::size_t size) {
        if (size > static_cast<std::size_t>(std::numeric_limits<int>::max()))
            throw std::invalid_argument("output buffer size must be in [0, INT_MAX]");
        return size;
    }

    void reset_put_area(std::size_t remaining = 0) {
        if (buffer_.empty() || !pipe_.valid()) {
            setp(nullptr, nullptr);
        } else {
            setp(buffer_.data(), buffer_.data() + buffer_.size());
            pbump(static_cast<int>(remaining));
        }
    }

    result<std::size_t> write(const char* data, std::size_t count) {
        auto result = pipe_.write_some(std::as_bytes(std::span{data, count}),
                                       options_.io_timeout, options_.stop);
        if (!result) {
            last_error_ = result.error();
            return std::unexpected(result.error());
        }
        if (*result == 0 && count != 0) {
            last_error_ = error{std::make_error_code(std::errc::io_error),
                                "pipe write made no progress"};
            return std::unexpected(*last_error_);
        }
        return *result;
    }

    [[noreturn]] void throw_last_error() const {
        throw std::system_error(last_error_->code, last_error_->operation);
    }

    void ensure_open() {
        if (!pipe_.valid()) {
            last_error_ = error{std::make_error_code(std::errc::bad_file_descriptor),
                                "write to closed pipe stream"};
            throw_last_error();
        }
    }

    result<void> flush_pending() {
        const auto count = pbase() ? static_cast<std::size_t>(pptr() - pbase()) : 0;
        std::size_t sent = 0;
        while (sent < count) {
            auto result = write(buffer_.data() + sent, count - sent);
            if (!result) {
                // A short successful write followed by an error must not cause
                // already transmitted bytes to be sent twice on a later retry.
                const auto remaining = count - sent;
                if (sent) std::memmove(buffer_.data(), buffer_.data() + sent, remaining);
                reset_put_area(remaining);
                return std::unexpected(result.error());
            }
            sent += *result;
        }
        reset_put_area();
        return {};
    }

    void write_direct(const char* data, std::size_t count) {
        std::size_t sent = 0;
        while (sent < count) {
            auto result = write(data + sent, count - sent);
            if (!result) throw_last_error();
            sent += *result;
        }
    }

protected:
    int_type overflow(int_type value = traits_type::eof()) override {
        if (!flush_pending()) throw_last_error();
        if (traits_type::eq_int_type(value, traits_type::eof()))
            return traits_type::not_eof(value);
        ensure_open();
        const auto ch = traits_type::to_char_type(value);
        if (buffer_.empty()) {
            write_direct(&ch, 1);
        } else {
            *pptr() = ch;
            pbump(1);
        }
        return value;
    }

    std::streamsize xsputn(const char* data, std::streamsize count) override {
        if (count <= 0) return 0;
        ensure_open();
        if (buffer_.empty()) {
            write_direct(data, static_cast<std::size_t>(count));
            return count;
        }
        std::streamsize accepted = 0;
        while (accepted < count) {
            if (pptr() == epptr() && !flush_pending()) throw_last_error();
            const auto remaining = count - accepted;
            if (pptr() == pbase() && static_cast<std::size_t>(remaining) >= buffer_.size()) {
                write_direct(data + accepted, static_cast<std::size_t>(remaining));
                return count;
            }
            const auto n = std::min(remaining, static_cast<std::streamsize>(epptr() - pptr()));
            std::memcpy(pptr(), data + accepted, static_cast<std::size_t>(n));
            pbump(static_cast<int>(n));
            accepted += n;
        }
        return accepted;
    }

    int sync() override { return flush_pending() ? 0 : -1; }

public:
    explicit output_buffer(pipe_writer pipe, output_stream_options options)
        : pipe_(std::move(pipe)), options_(std::move(options)),
          buffer_(checked_size(options_.buffer_size)) {
        reset_put_area();
    }
    ~output_buffer() override;
    output_buffer(const output_buffer&) = delete;
    output_buffer& operator=(const output_buffer&) = delete;
    output_buffer(output_buffer&&) = delete;
    output_buffer& operator=(output_buffer&&) = delete;

    const std::optional<error>& last_error() const noexcept { return last_error_; }
    bool is_open() const noexcept { return pipe_.valid(); }
    result<void> close() {
        auto result = flush_pending();
        pipe_.close();
        // No bytes may remain buffered after the endpoint has been closed.
        reset_put_area();
        return result;
    }
};

} // namespace cxxproc::detail

export namespace cxxproc {

// Ownership transfer prevents communicate() and an adapter from consuming the
// same pipe. Different endpoints may be used by different threads; one stream
// object still requires external synchronization if shared.
class pipe_istream final : public std::istream {
    detail::input_buffer buffer_;
public:
    explicit pipe_istream(pipe_reader pipe, input_stream_options options = {})
        : std::istream(nullptr), buffer_(std::move(pipe), std::move(options)) {
        std::istream::rdbuf(&buffer_);
    }
    ~pipe_istream() override;
    pipe_istream(const pipe_istream&) = delete;
    pipe_istream& operator=(const pipe_istream&) = delete;
    pipe_istream(pipe_istream&&) = delete;
    pipe_istream& operator=(pipe_istream&&) = delete;
    const std::optional<error>& last_error() const noexcept { return buffer_.last_error(); }
    bool is_open() const noexcept { return buffer_.is_open(); }
    void close() noexcept { buffer_.close(); }
};

class pipe_ostream final : public std::ostream {
    detail::output_buffer buffer_;
public:
    explicit pipe_ostream(pipe_writer pipe, output_stream_options options = {})
        : std::ostream(nullptr), buffer_(std::move(pipe), std::move(options)) {
        std::ostream::rdbuf(&buffer_);
    }
    pipe_ostream(const pipe_ostream&) = delete;
    pipe_ostream& operator=(const pipe_ostream&) = delete;
    pipe_ostream(pipe_ostream&&) = delete;
    pipe_ostream& operator=(pipe_ostream&&) = delete;
    // No implicit flush: destruction closes the endpoint and discards any
    // optional user-space buffer without performing potentially blocking I/O.
    ~pipe_ostream() override;
    const std::optional<error>& last_error() const noexcept { return buffer_.last_error(); }
    bool is_open() const noexcept { return buffer_.is_open(); }
    // Result-based operation, independent of the stream's exception mask.
    // Flushes outstanding bytes, then closes even if flushing fails. A prior
    // failed stream state is also reported, so checking only finish() cannot
    // silently overlook an earlier unbuffered write failure.
    result<void> close() {
        auto closed = buffer_.close();
        if (!closed || !fail()) return closed;
        if (buffer_.last_error()) return std::unexpected(*buffer_.last_error());
        return std::unexpected(error{std::make_error_code(std::errc::io_error),
                                      "pipe output stream is in a failed state"});
    }
    result<void> finish() { return close(); }
};

} // namespace cxxproc

// Anchor virtual destruction in this module. Besides keeping implementation
// details out of importers, this avoids GCC 14's missing optional<error>
// destructor instantiation when an importer emits a virtual destructor thunk.
namespace cxxproc::detail {
input_buffer::~input_buffer() = default;
output_buffer::~output_buffer() = default;
}
namespace cxxproc {
pipe_istream::~pipe_istream() = default;
pipe_ostream::~pipe_ostream() = default;
}
