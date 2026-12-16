module;
#ifndef NOMINMAX
#define NOMINMAX
#endif
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef _WIN32_WINNT
#define _WIN32_WINNT 0x0A00
#endif
#include <windows.h>
#include <bcrypt.h>
#ifndef CXXPROC_IMPORT_STD
#include <algorithm>
#include <array>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <cwchar>
#include <expected>
#include <filesystem>
#include <functional>
#include <limits>
#include <map>
#include <memory>
#include <optional>
#include <span>
#include <stop_token>
#include <string>
#include <string_view>
#include <system_error>
#include <utility>
#include <vector>
#endif

module cxxproc;
#ifdef CXXPROC_IMPORT_STD
import std;
#endif

namespace cxxproc {
namespace {

using clock_type = std::chrono::steady_clock;
using deadline_type = std::optional<clock_type::time_point>;

error win_error(std::string operation, DWORD value = GetLastError()) {
    return {std::error_code(static_cast<int>(value), std::system_category()),
            std::move(operation)};
}

error generic_error(std::errc value, std::string operation) {
    return {std::make_error_code(value), std::move(operation)};
}

class unique_handle {
    HANDLE value_ = nullptr;
public:
    unique_handle() noexcept = default;
    explicit unique_handle(HANDLE value) noexcept : value_(value) {}
    ~unique_handle() { reset(); }
    unique_handle(unique_handle&& other) noexcept
        : value_(std::exchange(other.value_, nullptr)) {}
    unique_handle& operator=(unique_handle&& other) noexcept {
        if (this != &other) reset(std::exchange(other.value_, nullptr));
        return *this;
    }
    unique_handle(const unique_handle&) = delete;
    unique_handle& operator=(const unique_handle&) = delete;
    explicit operator bool() const noexcept {
        return value_ && value_ != INVALID_HANDLE_VALUE;
    }
    HANDLE get() const noexcept { return value_; }
    void reset(HANDLE value = nullptr) noexcept {
        if (*this) CloseHandle(value_);
        value_ = value;
    }
};

result<unique_handle> make_event() {
    unique_handle event(CreateEventW(nullptr, TRUE, FALSE, nullptr));
    if (!event) return std::unexpected(win_error("CreateEventW"));
    return event;
}

bool contains_nul(std::string_view s) noexcept {
    return s.find('\0') != std::string_view::npos;
}

bool path_contains_nul(const std::filesystem::path& path) noexcept {
    return path.native().find(L'\0') != std::wstring::npos;
}

result<std::wstring> from_utf8(std::string_view text, std::string_view field) {
    if (contains_nul(text))
        return std::unexpected(generic_error(std::errc::invalid_argument,
                                            std::string(field) + " contains NUL"));
    if (text.empty()) return std::wstring{};
    if (text.size() > static_cast<std::size_t>(std::numeric_limits<int>::max()))
        return std::unexpected(generic_error(std::errc::value_too_large,
                                            std::string(field)));
    const int size = MultiByteToWideChar(CP_UTF8, MB_ERR_INVALID_CHARS, text.data(),
                                      static_cast<int>(text.size()), nullptr, 0);
    if (!size) return std::unexpected(win_error("UTF-8 conversion: " + std::string(field)));
    std::wstring result(static_cast<std::size_t>(size), L'\0');
    if (!MultiByteToWideChar(CP_UTF8, MB_ERR_INVALID_CHARS, text.data(),
                            static_cast<int>(text.size()), result.data(), size))
        return std::unexpected(win_error("UTF-8 conversion: " + std::string(field)));
    return result;
}

// Microsoft CRT convention. This is deliberately not shell escaping.
std::wstring quote_argument(std::wstring_view argument) {
    std::wstring result(1, L'"');
    std::size_t backslashes = 0;
    for (const wchar_t ch : argument) {
        if (ch == L'\\') {
            ++backslashes;
            continue;
        }
        if (ch == L'"') {
            result.append(backslashes * 2 + 1, L'\\');
        } else {
            result.append(backslashes, L'\\');
        }
        backslashes = 0;
        result.push_back(ch);
    }
    result.append(backslashes * 2, L'\\');
    result.push_back(L'"');
    return result;
}

struct ordinal_less {
    bool operator()(const std::wstring& left, const std::wstring& right) const noexcept {
        return CompareStringOrdinal(left.c_str(), -1, right.c_str(), -1, TRUE)
               == CSTR_LESS_THAN;
    }
};

using environment_map = std::map<std::wstring, std::wstring, ordinal_less>;

result<environment_map> make_environment(const environment& options) {
    environment_map result;
    if (options.inherit) {
        struct env_deleter {
            void operator()(wchar_t* ptr) const noexcept { FreeEnvironmentStringsW(ptr); }
        };
        std::unique_ptr<wchar_t, env_deleter> inherited(GetEnvironmentStringsW());
        if (!inherited) return std::unexpected(win_error("GetEnvironmentStringsW"));
        for (const wchar_t* cursor = inherited.get(); *cursor;) {
            const std::wstring_view entry(cursor);
            const auto equal = entry.find(L'=', entry.front() == L'=' ? 1 : 0);
            if (equal != std::wstring_view::npos)
                result.insert_or_assign(std::wstring(entry.substr(0, equal)),
                                        std::wstring(entry.substr(equal + 1)));
            cursor += entry.size() + 1;
        }
    }
    for (const auto& [key, value] : options.changes) {
        if (key.empty() || key.find('=') != std::string::npos || contains_nul(key))
            return std::unexpected(generic_error(std::errc::invalid_argument,
                                                "environment variable name"));
        auto name = from_utf8(key, "environment variable name");
        if (!name) return std::unexpected(name.error());
        if (!value) {
            result.erase(*name);
            continue;
        }
        auto converted = from_utf8(*value, "environment variable value");
        if (!converted) return std::unexpected(converted.error());
        result.insert_or_assign(std::move(*name), std::move(*converted));
    }
    return result;
}

std::vector<wchar_t> environment_block(const environment_map& values) {
    std::vector<wchar_t> result;
    for (const auto& [key, value] : values) {
        result.insert(result.end(), key.begin(), key.end());
        result.push_back(L'=');
        result.insert(result.end(), value.begin(), value.end());
        result.push_back(L'\0');
    }
    if (result.empty()) result.push_back(L'\0');
    result.push_back(L'\0');
    return result;
}

bool drive_relative(const std::filesystem::path& path) {
    return path.has_root_name() && !path.has_root_directory();
}

result<std::filesystem::path> effective_cwd(const command& cmd) {
    if (cmd.cwd && (path_contains_nul(*cmd.cwd) || drive_relative(*cmd.cwd)))
        return std::unexpected(generic_error(std::errc::invalid_argument, "cwd"));
    std::error_code ec;
    auto result = cmd.cwd ? std::filesystem::absolute(*cmd.cwd, ec)
                          : std::filesystem::current_path(ec);
    if (ec) return std::unexpected(error{ec, "resolve cwd"});
    return result.lexically_normal();
}

result<std::filesystem::path> resolve_program(const command& cmd,
                                              const std::filesystem::path& cwd,
                                              const environment_map& env) {
    if (cmd.program.empty() || path_contains_nul(cmd.program) || drive_relative(cmd.program)
        || cmd.program.native().find(L'"') != std::wstring::npos)
        return std::unexpected(generic_error(std::errc::invalid_argument, "program"));
    auto program = cmd.program;
    if (!program.has_extension()) program += L".exe";
    if (program.has_parent_path() || program.has_root_path() || !cmd.search_path)
        return (cwd / program).lexically_normal();
    const auto path = env.find(L"PATH");
    if (path == env.end())
        return std::unexpected(generic_error(std::errc::no_such_file_or_directory,
                                            "program search: child PATH is absent"));
    std::wstring_view remaining = path->second;
    for (;;) {
        const auto separator = remaining.find(L';');
        auto directory = remaining.substr(0, separator);
        if (directory.size() >= 2 && directory.front() == L'"' && directory.back() == L'"')
            directory = directory.substr(1, directory.size() - 2);
        const std::filesystem::path base(directory);
        if (!drive_relative(base)) {
            const auto candidate = (cwd / base / program).lexically_normal();
            const DWORD attributes = GetFileAttributesW(candidate.c_str());
            if (attributes != INVALID_FILE_ATTRIBUTES && !(attributes & FILE_ATTRIBUTE_DIRECTORY))
                return candidate;
        }
        if (separator == std::wstring_view::npos) break;
        remaining.remove_prefix(separator + 1);
    }
    return std::unexpected(generic_error(std::errc::no_such_file_or_directory,
                                        "program search in child PATH"));
}

struct restricted_security {
    std::vector<std::byte> token_info;
    std::vector<std::byte> acl_storage;
    SECURITY_DESCRIPTOR descriptor{};

    result<void> initialize() {
        HANDLE raw = nullptr;
        if (!OpenThreadToken(GetCurrentThread(), TOKEN_QUERY, TRUE, &raw)) {
            const auto failure = GetLastError();
            if (failure != ERROR_NO_TOKEN) return std::unexpected(win_error("OpenThreadToken", failure));
            if (!OpenProcessToken(GetCurrentProcess(), TOKEN_QUERY, &raw))
                return std::unexpected(win_error("OpenProcessToken"));
        }
        unique_handle token(raw);
        DWORD required = 0;
        GetTokenInformation(token.get(), TokenUser, nullptr, 0, &required);
        if (GetLastError() != ERROR_INSUFFICIENT_BUFFER)
            return std::unexpected(win_error("GetTokenInformation size"));
        token_info.resize(required);
        if (!GetTokenInformation(token.get(), TokenUser, token_info.data(), required, &required))
            return std::unexpected(win_error("GetTokenInformation"));
        const auto* user = reinterpret_cast<const TOKEN_USER*>(token_info.data());
        const DWORD acl_size = sizeof(ACL) + sizeof(ACCESS_ALLOWED_ACE) - sizeof(DWORD)
                             + GetLengthSid(user->User.Sid);
        acl_storage.resize(acl_size);
        auto* acl = reinterpret_cast<ACL*>(acl_storage.data());
        if (!InitializeAcl(acl, acl_size, ACL_REVISION)
            || !AddAccessAllowedAce(acl, ACL_REVISION, FILE_ALL_ACCESS, user->User.Sid)
            || !InitializeSecurityDescriptor(&descriptor, SECURITY_DESCRIPTOR_REVISION)
            || !SetSecurityDescriptorDacl(&descriptor, TRUE, acl, FALSE))
            return std::unexpected(win_error("initialize pipe security descriptor"));
        return {};
    }
};

struct pipe_pair { unique_handle parent; unique_handle child; };

result<pipe_pair> make_pipe_pair(bool parent_writes) {
    restricted_security security;
    if (auto prepared = security.initialize(); !prepared)
        return std::unexpected(prepared.error());
    std::array<unsigned char, 16> random{};
    if (BCryptGenRandom(nullptr, random.data(), static_cast<ULONG>(random.size()),
                        BCRYPT_USE_SYSTEM_PREFERRED_RNG) != 0)
        return std::unexpected(generic_error(std::errc::io_error, "BCryptGenRandom pipe name"));
    std::wstring name = L"\\\\.\\pipe\\cxxproc-";
    constexpr wchar_t digits[] = L"0123456789abcdef";
    for (const auto byte : random) {
        name.push_back(digits[byte >> 4]);
        name.push_back(digits[byte & 15]);
    }
    SECURITY_ATTRIBUTES server_attributes{sizeof(SECURITY_ATTRIBUTES), &security.descriptor, FALSE};
    SECURITY_ATTRIBUTES child_attributes{sizeof(SECURITY_ATTRIBUTES), nullptr, TRUE};
    const DWORD access = parent_writes ? PIPE_ACCESS_OUTBOUND : PIPE_ACCESS_INBOUND;
    unique_handle parent(CreateNamedPipeW(name.c_str(),
        access | FILE_FLAG_OVERLAPPED | FILE_FLAG_FIRST_PIPE_INSTANCE,
        PIPE_TYPE_BYTE | PIPE_READMODE_BYTE | PIPE_WAIT | PIPE_REJECT_REMOTE_CLIENTS,
        1, 64 * 1024, 64 * 1024, 0, &server_attributes));
    if (!parent) return std::unexpected(win_error("CreateNamedPipeW"));
    unique_handle child(CreateFileW(name.c_str(), parent_writes ? GENERIC_READ : GENERIC_WRITE,
        0, &child_attributes, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr));
    if (!child) return std::unexpected(win_error("CreateFileW pipe client"));
    auto event = make_event();
    if (!event) return std::unexpected(event.error());
    OVERLAPPED connection{};
    connection.hEvent = event->get();
    if (!ConnectNamedPipe(parent.get(), &connection)) {
        const DWORD failure = GetLastError();
        if (failure == ERROR_IO_PENDING) {
            DWORD ignored = 0;
            if (!GetOverlappedResult(parent.get(), &connection, &ignored, TRUE))
                return std::unexpected(win_error("ConnectNamedPipe completion"));
        } else if (failure != ERROR_PIPE_CONNECTED) {
            return std::unexpected(win_error("ConnectNamedPipe", failure));
        }
    }
    return pipe_pair{std::move(parent), std::move(child)};
}

result<unique_handle> open_redirect(const redirect& spec, bool input,
                                     const std::filesystem::path& cwd) {
    SECURITY_ATTRIBUTES attributes{sizeof(SECURITY_ATTRIBUTES), nullptr, TRUE};
    auto path = spec.kind == redirect_kind::null ? std::filesystem::path(L"NUL") : spec.path;
    if (path.empty() || path_contains_nul(path) || drive_relative(path))
        return std::unexpected(generic_error(std::errc::invalid_argument, "redirection path"));
    if (spec.kind == redirect_kind::file) path = (cwd / path).lexically_normal();
    const DWORD access = input ? GENERIC_READ : (spec.append ? FILE_APPEND_DATA : GENERIC_WRITE);
    const DWORD disposition = input || spec.kind == redirect_kind::null ? OPEN_EXISTING
                              : spec.append ? OPEN_ALWAYS : CREATE_ALWAYS;
    unique_handle file(CreateFileW(path.c_str(), access,
        FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE, &attributes,
        disposition, FILE_ATTRIBUTE_NORMAL, nullptr));
    if (!file) return std::unexpected(win_error("CreateFileW redirection"));
    return file;
}

result<unique_handle> inherit_standard(DWORD selector, bool input,
                                       const std::filesystem::path& cwd) {
    const HANDLE source = GetStdHandle(selector);
    if (!source || source == INVALID_HANDLE_VALUE)
        return open_redirect(redirect::null(), input, cwd);
    HANDLE duplicate = nullptr;
    if (!DuplicateHandle(GetCurrentProcess(), source, GetCurrentProcess(), &duplicate,
                         0, TRUE, DUPLICATE_SAME_ACCESS))
        return std::unexpected(win_error("DuplicateHandle standard stream"));
    return unique_handle(duplicate);
}

class attribute_list {
    std::vector<std::byte> storage_;
    LPPROC_THREAD_ATTRIBUTE_LIST value_ = nullptr;
public:
    ~attribute_list() { if (value_) DeleteProcThreadAttributeList(value_); }
    result<void> initialize(std::span<HANDLE> handles) {
        SIZE_T bytes = 0;
        InitializeProcThreadAttributeList(nullptr, 1, 0, &bytes);
        if (!bytes) return std::unexpected(win_error("InitializeProcThreadAttributeList size"));
        storage_.resize(bytes);
        auto* candidate = reinterpret_cast<LPPROC_THREAD_ATTRIBUTE_LIST>(storage_.data());
        if (!InitializeProcThreadAttributeList(candidate, 1, 0, &bytes))
            return std::unexpected(win_error("InitializeProcThreadAttributeList"));
        value_ = candidate;
        if (!UpdateProcThreadAttribute(value_, 0, PROC_THREAD_ATTRIBUTE_HANDLE_LIST,
                                       handles.data(), handles.size_bytes(), nullptr, nullptr))
            return std::unexpected(win_error("UpdateProcThreadAttribute HANDLE_LIST"));
        return {};
    }
    LPPROC_THREAD_ATTRIBUTE_LIST get() const noexcept { return value_; }
};

deadline_type make_deadline(std::optional<milliseconds> timeout) {
    if (!timeout) return {};
    const auto now = clock_type::now();
    const auto room = std::chrono::duration_cast<milliseconds>(clock_type::time_point::max() - now);
    return *timeout >= room ? clock_type::time_point::max() : now + *timeout;
}

DWORD remaining_ms(deadline_type deadline) {
    if (!deadline) return INFINITE;
    const auto now = clock_type::now();
    if (now >= *deadline) return 0;
    const auto value = std::chrono::ceil<milliseconds>(*deadline - now).count();
    return static_cast<DWORD>(std::min<std::uint64_t>(static_cast<std::uint64_t>(value), INFINITE - 1));
}

deadline_type earlier(deadline_type a, deadline_type b) {
    if (!a) return b;
    if (!b) return a;
    return std::min(*a, *b);
}

bool broken_pipe(DWORD code) noexcept {
    return code == ERROR_BROKEN_PIPE || code == ERROR_PIPE_NOT_CONNECTED
        || code == ERROR_NO_DATA || code == ERROR_HANDLE_EOF;
}

// Every outstanding request is reaped before this stack object and its buffer
// can disappear. CancelIoEx alone is insufficient for that lifetime contract.
struct io_request {
    HANDLE handle = nullptr;
    OVERLAPPED overlapped{};
    bool pending = false;

    io_request(HANDLE native, HANDLE event) noexcept : handle(native) {
        overlapped.hEvent = event;
    }
    ~io_request() { cancel(); }
    io_request(const io_request&) = delete;
    io_request& operator=(const io_request&) = delete;

    std::optional<DWORD> cancel() noexcept {
        if (!pending) return {};
        CancelIoEx(handle, &overlapped);
        DWORD bytes = 0;
        const BOOL finished = GetOverlappedResult(handle, &overlapped, &bytes, TRUE);
        pending = false;
        return finished ? std::optional<DWORD>(bytes) : std::nullopt;
    }

    result<std::optional<std::size_t>> finish(bool input) {
        DWORD transferred = 0;
        if (!GetOverlappedResult(handle, &overlapped, &transferred, FALSE)) {
            const DWORD code = GetLastError();
            if (code == ERROR_IO_INCOMPLETE) return std::optional<std::size_t>{};
            pending = false;
            if (broken_pipe(code)) {
                if (!input) return std::optional<std::size_t>(0);
                return std::unexpected(generic_error(std::errc::broken_pipe, "WriteFile"));
            }
            return std::unexpected(win_error(input ? "WriteFile completion" : "ReadFile completion", code));
        }
        pending = false;
        return std::optional<std::size_t>(transferred);
    }

    result<std::optional<std::size_t>> start(bool input, void* buffer, std::size_t bytes) {
        const HANDLE event = overlapped.hEvent;
        overlapped = {};
        overlapped.hEvent = event;
        ResetEvent(event);
        const DWORD amount = static_cast<DWORD>(std::min<std::size_t>(bytes, MAXDWORD));
        const BOOL success = input
            ? WriteFile(handle, buffer, amount, nullptr, &overlapped)
            : ReadFile(handle, buffer, amount, nullptr, &overlapped);
        if (!success) {
            const DWORD code = GetLastError();
            if (code == ERROR_IO_PENDING) {
                pending = true;
                return std::optional<std::size_t>{};
            }
            if (broken_pipe(code)) {
                if (!input) return std::optional<std::size_t>(0);
                return std::unexpected(generic_error(std::errc::broken_pipe, "WriteFile"));
            }
            return std::unexpected(win_error(input ? "WriteFile" : "ReadFile", code));
        }
        return finish(input);
    }
};

} // namespace

namespace detail {

struct pipe_state {
    unique_handle handle;
    unique_handle event;
    pipe_state(unique_handle handle_, unique_handle event_)
        : handle(std::move(handle_)), event(std::move(event_)) {}
};

struct process_state {
    unique_handle handle;
    DWORD pid = 0;
    std::optional<exit_status> status;
    ~process_state() {
        if (handle && !status) {
            TerminateProcess(handle.get(), ERROR_PROCESS_ABORTED);
            WaitForSingleObject(handle.get(), INFINITE);
        }
    }
};

} // namespace detail

namespace {

result<std::unique_ptr<detail::pipe_state>> make_pipe_state(unique_handle handle) {
    auto event = make_event();
    if (!event) return std::unexpected(event.error());
    return std::make_unique<detail::pipe_state>(std::move(handle), std::move(*event));
}

result<std::size_t> blocking_io(detail::pipe_state& pipe, bool input, void* data,
                                std::size_t size, std::optional<milliseconds> timeout,
                                std::stop_token stop) {
    if (timeout && timeout->count() < 0)
        return std::unexpected(generic_error(std::errc::invalid_argument, "negative I/O timeout"));
    if (stop.stop_requested())
        return std::unexpected(generic_error(std::errc::operation_canceled, "pipe I/O"));
    if (!size) return 0;
    const auto deadline = make_deadline(timeout);
    unique_handle stop_event;
    if (stop.stop_possible()) {
        auto event = make_event();
        if (!event) return std::unexpected(event.error());
        stop_event = std::move(*event);
    }
    std::stop_callback stop_callback(stop, [event = stop_event.get()]() noexcept {
        if (event) SetEvent(event);
    });
    io_request request(pipe.handle.get(), pipe.event.get());
    auto started = request.start(input, data, size);
    if (!started) return std::unexpected(started.error());
    if (*started) return **started;
    std::array<HANDLE, 2> handles{pipe.event.get(), stop_event.get()};
    const DWORD count = stop_event ? 2 : 1;
    for (;;) {
        const DWORD status = WaitForMultipleObjects(count, handles.data(), FALSE, remaining_ms(deadline));
        if (status == WAIT_FAILED) return std::unexpected(win_error("WaitForMultipleObjects pipe"));
        // Give a completed operation priority over cancellation/deadline: its
        // transferred byte count remains visible to the caller.
        auto finished = request.finish(input);
        if (!finished) return std::unexpected(finished.error());
        if (*finished) return **finished;
        if (stop.stop_requested()) {
            if (auto raced_completion = request.cancel()) return *raced_completion;
            return std::unexpected(generic_error(std::errc::operation_canceled, "pipe I/O"));
        }
        if (deadline && clock_type::now() >= *deadline) {
            if (auto raced_completion = request.cancel()) return *raced_completion;
            return std::unexpected(generic_error(std::errc::timed_out, "pipe I/O"));
        }
    }
}

} // namespace

pipe_reader::pipe_reader() noexcept = default;
pipe_reader::pipe_reader(std::unique_ptr<detail::pipe_state> state) : state_(std::move(state)) {}
pipe_reader::~pipe_reader() = default;
pipe_reader::pipe_reader(pipe_reader&&) noexcept = default;
pipe_reader& pipe_reader::operator=(pipe_reader&&) noexcept = default;
bool pipe_reader::valid() const noexcept { return state_ && static_cast<bool>(state_->handle); }
void pipe_reader::close() noexcept { state_.reset(); }
result<std::size_t> pipe_reader::read_some(std::span<std::byte> buffer,
                                          std::optional<milliseconds> timeout,
                                          std::stop_token stop) {
    if (!valid()) return std::unexpected(generic_error(std::errc::bad_file_descriptor, "read_some"));
    return blocking_io(*state_, false, buffer.data(), buffer.size(), timeout, stop);
}

pipe_writer::pipe_writer() noexcept = default;
pipe_writer::pipe_writer(std::unique_ptr<detail::pipe_state> state) : state_(std::move(state)) {}
pipe_writer::~pipe_writer() = default;
pipe_writer::pipe_writer(pipe_writer&&) noexcept = default;
pipe_writer& pipe_writer::operator=(pipe_writer&&) noexcept = default;
bool pipe_writer::valid() const noexcept { return state_ && static_cast<bool>(state_->handle); }
void pipe_writer::close() noexcept { state_.reset(); }
result<std::size_t> pipe_writer::write_some(std::span<const std::byte> buffer,
                                          std::optional<milliseconds> timeout,
                                          std::stop_token stop) {
    if (!valid()) return std::unexpected(generic_error(std::errc::bad_file_descriptor, "write_some"));
    return blocking_io(*state_, true, const_cast<std::byte*>(buffer.data()), buffer.size(), timeout, stop);
}

process::process() noexcept = default;
process::~process() {
    input_.close();
    output_.close();
    error_.close();
    state_.reset();
}
process::process(process&&) noexcept = default;
process& process::operator=(process&& other) noexcept {
    if (this != &other) {
        input_.close();
        output_.close();
        error_.close();
        state_.reset();
        state_ = std::move(other.state_);
        input_ = std::move(other.input_);
        output_ = std::move(other.output_);
        error_ = std::move(other.error_);
    }
    return *this;
}
bool process::valid() const noexcept { return state_ && static_cast<bool>(state_->handle); }
std::uint64_t process::id() const noexcept { return state_ ? state_->pid : 0; }

result<process> process::spawn(const command& cmd) {
    if (cmd.in.kind == redirect_kind::stdout_stream || cmd.out.kind == redirect_kind::stdout_stream)
        return std::unexpected(generic_error(std::errc::invalid_argument, "only stderr can merge into stdout"));
    auto environment = make_environment(cmd.env);
    if (!environment) return std::unexpected(environment.error());
    auto cwd = effective_cwd(cmd);
    if (!cwd) return std::unexpected(cwd.error());
    auto program = resolve_program(cmd, *cwd, *environment);
    if (!program) return std::unexpected(program.error());
    std::wstring command_line = quote_argument(program->native());
    for (const auto& argument : cmd.args) {
        auto converted = from_utf8(argument, "argument");
        if (!converted) return std::unexpected(converted.error());
        command_line.push_back(L' ');
        command_line += quote_argument(*converted);
    }
    if (command_line.size() >= 32767)
        return std::unexpected(generic_error(std::errc::argument_list_too_long, "CreateProcessW command line"));
    auto env_block = environment_block(*environment);

    process child;
    // Allocate ownership before CreateProcessW so an allocation failure cannot
    // orphan a successfully created child.
    child.state_ = std::make_unique<detail::process_state>();
    std::array<unique_handle, 3> child_ends;
    std::array<HANDLE, 3> standard{};
    std::array<const redirect*, 3> specs{&cmd.in, &cmd.out, &cmd.err};
    constexpr std::array<DWORD, 3> selectors{STD_INPUT_HANDLE, STD_OUTPUT_HANDLE, STD_ERROR_HANDLE};
    for (std::size_t index = 0; index < specs.size(); ++index) {
        const auto& spec = *specs[index];
        if (spec.kind == redirect_kind::stdout_stream) {
            standard[index] = standard[1];
            continue;
        }
        if (spec.kind == redirect_kind::pipe) {
            auto pair = make_pipe_pair(index == 0);
            if (!pair) return std::unexpected(pair.error());
            auto state = make_pipe_state(std::move(pair->parent));
            if (!state) return std::unexpected(state.error());
            if (index == 0) child.input_ = pipe_writer(std::move(*state));
            else if (index == 1) child.output_ = pipe_reader(std::move(*state));
            else child.error_ = pipe_reader(std::move(*state));
            child_ends[index] = std::move(pair->child);
        } else if (spec.kind == redirect_kind::inherit) {
            auto inherited = inherit_standard(selectors[index], index == 0, *cwd);
            if (!inherited) return std::unexpected(inherited.error());
            child_ends[index] = std::move(*inherited);
        } else if (spec.kind == redirect_kind::file || spec.kind == redirect_kind::null) {
            auto file = open_redirect(spec, index == 0, *cwd);
            if (!file) return std::unexpected(file.error());
            child_ends[index] = std::move(*file);
        } else {
            return std::unexpected(generic_error(std::errc::invalid_argument, "redirection kind"));
        }
        standard[index] = child_ends[index].get();
    }
    auto inherited = standard;
    const auto unique_end = std::unique(inherited.begin(), inherited.end());
    // stdout/stderr is the only possible duplicate, adjacent in this array.
    attribute_list attributes;
    auto initialized = attributes.initialize(std::span(inherited.begin(), unique_end));
    if (!initialized) return std::unexpected(initialized.error());
    STARTUPINFOEXW startup{};
    startup.StartupInfo.cb = sizeof(startup);
    startup.StartupInfo.dwFlags = STARTF_USESTDHANDLES;
    startup.StartupInfo.hStdInput = standard[0];
    startup.StartupInfo.hStdOutput = standard[1];
    startup.StartupInfo.hStdError = standard[2];
    startup.lpAttributeList = attributes.get();
    PROCESS_INFORMATION info{};
    if (!CreateProcessW(program->c_str(), command_line.data(), nullptr, nullptr, TRUE,
                         EXTENDED_STARTUPINFO_PRESENT | CREATE_UNICODE_ENVIRONMENT,
                         env_block.data(), cwd->c_str(), &startup.StartupInfo, &info))
        return std::unexpected(win_error("CreateProcessW"));
    child.state_->handle.reset(info.hProcess);
    child.state_->pid = info.dwProcessId;
    unique_handle thread(info.hThread);
    return child;
}

result<std::optional<exit_status>> process::try_wait() {
    if (!valid()) return std::unexpected(generic_error(std::errc::no_child_process, "try_wait"));
    if (state_->status) return state_->status;
    const DWORD status = WaitForSingleObject(state_->handle.get(), 0);
    if (status == WAIT_TIMEOUT) return std::optional<exit_status>{};
    if (status == WAIT_FAILED) return std::unexpected(win_error("WaitForSingleObject process"));
    DWORD code = 0;
    if (!GetExitCodeProcess(state_->handle.get(), &code))
        return std::unexpected(win_error("GetExitCodeProcess"));
    state_->status = exit_status{code, 0};
    return state_->status;
}

result<exit_status> process::wait(std::optional<milliseconds> timeout, std::stop_token stop) {
    if (timeout && timeout->count() < 0)
        return std::unexpected(generic_error(std::errc::invalid_argument, "negative wait timeout"));
    auto current = try_wait();
    if (!current) return std::unexpected(current.error());
    if (*current) return **current;
    const auto deadline = make_deadline(timeout);
    unique_handle stop_event;
    if (stop.stop_possible()) {
        auto event = make_event();
        if (!event) return std::unexpected(event.error());
        stop_event = std::move(*event);
    }
    std::stop_callback callback(stop, [event = stop_event.get()]() noexcept {
        if (event) SetEvent(event);
    });
    std::array<HANDLE, 2> handles{state_->handle.get(), stop_event.get()};
    for (;;) {
        if (stop.stop_requested())
            return std::unexpected(generic_error(std::errc::operation_canceled, "wait"));
        const DWORD status = WaitForMultipleObjects(stop_event ? 2 : 1, handles.data(), FALSE,
                                                    remaining_ms(deadline));
        if (status == WAIT_FAILED) return std::unexpected(win_error("WaitForMultipleObjects process"));
        current = try_wait();
        if (!current) return std::unexpected(current.error());
        if (*current) return **current;
        if (stop.stop_requested())
            return std::unexpected(generic_error(std::errc::operation_canceled, "wait"));
        if (deadline && clock_type::now() >= *deadline)
            return std::unexpected(generic_error(std::errc::timed_out, "wait"));
    }
}

result<void> process::terminate() {
    auto current = try_wait();
    if (!current) return std::unexpected(current.error());
    if (*current) return {};
    if (!TerminateProcess(state_->handle.get(), ERROR_PROCESS_ABORTED)) {
        const auto failure = GetLastError();
        current = try_wait();
        if (current && *current) return {};
        return std::unexpected(win_error("TerminateProcess", failure));
    }
    return {};
}

result<completion> process::communicate(const io_options& options) {
    if (!valid()) return std::unexpected(generic_error(std::errc::no_child_process, "communicate"));
    if (!options.buffer_size || options.buffer_size > MAXDWORD
        || (options.timeout && options.timeout->count() < 0)
        || options.post_exit_drain_timeout.count() < 0)
        return std::unexpected(generic_error(std::errc::invalid_argument, "communicate options"));
    if (!options.input.empty() && !input_.valid())
        return std::unexpected(generic_error(std::errc::invalid_argument, "input requires a stdin pipe"));

    try {
        completion result;
        const auto deadline = make_deadline(options.timeout);
        deadline_type drain_deadline;
        unique_handle stop_event;
        if (options.stop.stop_possible()) {
            auto event = make_event();
            if (!event) return std::unexpected(event.error());
            stop_event = std::move(*event);
        }
        std::stop_callback callback(options.stop, [event = stop_event.get()]() noexcept {
            if (event) SetEvent(event);
        });
        std::vector<std::byte> out_buffer(output_.valid() ? options.buffer_size : 0);
        std::vector<std::byte> err_buffer(error_.valid() ? options.buffer_size : 0);
        io_request input_request(input_.valid() ? input_.state_->handle.get() : nullptr,
                                 input_.valid() ? input_.state_->event.get() : nullptr);
        io_request output_request(output_.valid() ? output_.state_->handle.get() : nullptr,
                                  output_.valid() ? output_.state_->event.get() : nullptr);
        io_request error_request(error_.valid() ? error_.state_->handle.get() : nullptr,
                                 error_.valid() ? error_.state_->event.get() : nullptr);

        auto fail = [&](error failure) {
            if (!result.failure) result.failure = std::move(failure);
            if (result.reason == completion_reason::exited) result.reason = completion_reason::io_error;
        };
        auto accept = [&](channel source, std::span<const std::byte> bytes) {
            const bool stdout_channel = source == channel::stdout_stream;
            (stdout_channel ? result.stdout_bytes : result.stderr_bytes) += bytes.size();
            if (options.on_output) options.on_output(source, bytes);
            const bool capture = stdout_channel ? options.capture_stdout : options.capture_stderr;
            if (!capture) return;
            auto& destination = stdout_channel ? result.out : result.err;
            const auto room = options.max_capture_bytes - std::min(destination.size(), options.max_capture_bytes);
            const auto amount = std::min(bytes.size(), room);
            destination.append(reinterpret_cast<const char*>(bytes.data()), amount);
            if (amount != bytes.size()) {
                (stdout_channel ? result.stdout_truncated : result.stderr_truncated) = true;
                if (options.overflow == overflow_policy::terminate && result.reason == completion_reason::exited)
                    result.reason = completion_reason::capture_limit;
            }
        };
        auto close_input = [&] {
            if (auto written = input_request.cancel()) result.input_bytes += *written;
            input_.close();
        };
        auto close_outputs = [&] {
            output_request.cancel();
            error_request.cancel();
            output_.close();
            error_.close();
        };
        auto pump_output = [&](pipe_reader& pipe, io_request& request,
                               std::vector<std::byte>& buffer, channel source) -> bool {
            if (!pipe.valid()) return false;
            auto read = request.pending ? request.finish(false)
                                        : request.start(false, buffer.data(), buffer.size());
            if (!read) {
                fail(read.error());
                result.output_incomplete = true;
                pipe.close();
                return true;
            }
            if (!*read) return false;
            if (**read == 0) pipe.close();
            else accept(source, std::span<const std::byte>(buffer.data(), **read));
            return true;
        };
        auto emergency_cleanup = [&] {
            close_input();
            if (auto killed = terminate(); !killed) fail(killed.error());
            if (auto status = wait(); status) result.status = *status;
            else fail(status.error());
            // On abort, retain promptly available output without adding the normal
            // post-exit grace period to an already elapsed timeout. A finite quota
            // also prevents a surviving descendant from keeping this loop busy.
            constexpr std::size_t max_drain_rounds = 16;
            for (std::size_t round = 0; round < max_drain_rounds; ++round) {
                const bool progress_out = pump_output(output_, output_request, out_buffer, channel::stdout_stream);
                const bool progress_err = pump_output(error_, error_request, err_buffer, channel::stderr_stream);
                if (!progress_out && !progress_err) break;
            }
            result.output_incomplete = result.output_incomplete || output_.valid() || error_.valid();
            close_outputs();
        };

        if (options.input.empty()) close_input();
        for (;;) {
            auto status = try_wait();
            if (!status) { fail(status.error()); break; }
            if (*status) {
                result.status = **status;
                if (!drain_deadline) drain_deadline = make_deadline(options.post_exit_drain_timeout);
                if (input_.valid()) {
                    close_input();
                    result.stdin_closed_early = result.input_bytes < options.input.size();
                }
            }
            if (options.stop.stop_requested()) {
                result.reason = completion_reason::cancelled;
                break;
            }
            if (deadline && clock_type::now() >= *deadline) {
                result.reason = completion_reason::timed_out;
                break;
            }
            bool progress = false;
            // Each iteration advances every channel at most once. A perpetually
            // readable stdout cannot starve stderr, stdin, or cancellation.
            if (input_.valid()) {
                const auto offset = static_cast<std::size_t>(result.input_bytes);
                const auto remaining = options.input.size() - offset;
                auto written = input_request.pending ? input_request.finish(true)
                    : input_request.start(true, const_cast<char*>(options.input.data() + offset),
                                          std::min(remaining, options.buffer_size));
                if (!written) {
                    if (written.error().code == std::errc::broken_pipe) {
                        result.stdin_closed_early = true;
                        input_.close();
                    } else fail(written.error());
                    progress = true;
                } else if (*written) {
                    if (**written == 0 && remaining) {
                        fail(generic_error(std::errc::io_error, "zero-byte pipe write"));
                    } else result.input_bytes += **written;
                    if (result.input_bytes == options.input.size()) close_input();
                    progress = true;
                }
            }
            progress = pump_output(output_, output_request, out_buffer, channel::stdout_stream) || progress;
            progress = pump_output(error_, error_request, err_buffer, channel::stderr_stream) || progress;
            if (result.reason != completion_reason::exited) break;
            if (state_->status && !output_.valid() && !error_.valid()) break;
            if (drain_deadline && clock_type::now() >= *drain_deadline) {
                result.reason = completion_reason::drain_timeout;
                result.output_incomplete = output_.valid() || error_.valid();
                close_outputs();
                break;
            }
            if (progress) continue;

            std::array<HANDLE, 5> handles{};
            DWORD count = 0;
            if (input_request.pending) handles[count++] = input_request.overlapped.hEvent;
            if (output_request.pending) handles[count++] = output_request.overlapped.hEvent;
            if (error_request.pending) handles[count++] = error_request.overlapped.hEvent;
            if (!state_->status) handles[count++] = state_->handle.get();
            if (stop_event) handles[count++] = stop_event.get();
            // If the child exited and no pipes remain, the loop already broke.
            if (!count) break;
            const DWORD waited = WaitForMultipleObjects(count, handles.data(), FALSE,
                                                        remaining_ms(earlier(deadline, drain_deadline)));
            if (waited == WAIT_FAILED) { fail(win_error("WaitForMultipleObjects communicate")); break; }
        }
        if (result.reason != completion_reason::exited && result.reason != completion_reason::drain_timeout)
            emergency_cleanup();
        else {
            close_input();
            close_outputs();
            if (!state_->status) {
                if (auto status = wait(); status) result.status = *status;
                else fail(status.error());
            }
        }
        return result;
    } catch (...) {
        // The io_request destructors have already cancelled/reaped pending I/O
        // before its buffers were destroyed. Native cleanup cannot allocate or
        // throw, including when the original exception was std::bad_alloc.
        input_.close();
        output_.close();
        error_.close();
        state_.reset();
        throw;
    }
}

} // namespace cxxproc
