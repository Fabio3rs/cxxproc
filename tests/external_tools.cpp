#include <array>
#include <chrono>
#include <cstddef>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <sstream>
#include <stdexcept>
#include <string>
#include <string_view>
#include <utility>

import cxxproc.buffered;
#ifdef CXXPROC_TEST_EXTERNAL_PIPELINE
import cxxproc.pipeline;
#endif
#ifdef CXXPROC_TEST_EXTERNAL_PTY
import cxxproc.pty;
#endif

namespace fs = std::filesystem;
using namespace std::chrono_literals;

extern "C" int cxxproc_external_symbol_fixture() { return 42; }

namespace {

constexpr auto timeout = 5s;

void require(bool ok, const char* message) {
    if (!ok) throw std::runtime_error(message);
}

template<class T>
T must(cxxproc::result<T> value) {
    if (!value) throw std::runtime_error(value.error().message());
    return std::move(*value);
}

void must(cxxproc::result<void> value) {
    if (!value) throw std::runtime_error(value.error().message());
}

void ensure_success(const cxxproc::completion& done) {
    if (!done.success())
        throw std::runtime_error("tool exited with code " + std::to_string(done.status.code) + ": " + done.err);
}

std::string_view text(std::span<const std::byte> bytes) {
    return {reinterpret_cast<const char*>(bytes.data()), bytes.size()};
}

struct temporary_directory {
    fs::path path;
    temporary_directory() {
        const auto timestamp = std::chrono::steady_clock::now().time_since_epoch().count();
        for (int i = 0; i < 32; ++i) {
            auto candidate = fs::temp_directory_path() /
                ("cxxproc-tool-" + std::to_string(timestamp) + "-" + std::to_string(i));
            if (fs::create_directory(candidate)) {
                path = std::move(candidate);
                return;
            }
        }
        throw std::runtime_error("could not create temporary directory");
    }
    ~temporary_directory() {
        std::error_code ignored;
        fs::remove_all(path, ignored);
    }
};

void git_batch(const fs::path& git) {
    temporary_directory workspace;
    static constexpr char bytes[] = "hello\0git\n";
    constexpr std::string_view blob(bytes, sizeof(bytes) - 1);
    cxxproc::command command{.program = git, .cwd = workspace.path,
        .env = {.inherit = false, .changes = {{"GIT_CONFIG_NOSYSTEM", "1"},
                                            {"HOME", workspace.path.string()}}}};
    command.args = {"init", "--quiet"};
    ensure_success(must(cxxproc::run(command, {.timeout = timeout})));
    command.args = {"hash-object", "-w", "--stdin"};
    auto hashed = must(cxxproc::run(command, {.input = blob, .timeout = timeout}));
    ensure_success(hashed);
    require(hashed.out.ends_with('\n'), "missing Git object ID");
    hashed.out.pop_back();

    command.args = {"cat-file", "--batch-command"};
    command.err = cxxproc::redirect::inherit();
    auto child = must(cxxproc::spawn(command));
    cxxproc::buffered_reader output(child.take_stdout());
    const auto header = hashed.out + " blob " + std::to_string(blob.size());
    for (const auto request : {"info ", "contents "}) {
        must(child.stdin_pipe().write_all(request + hashed.out + "\n", timeout));
        auto line = must(output.read_line(256, {.timeout = timeout}));
        require(line.delimiter_found && text(line.bytes) == header, "Git batch header mismatch");
    }
    std::array<std::byte, blob.size() + 1> body{};
    require(must(output.read_exactly(body, {.timeout = timeout})) && text(body) == std::string(bytes, sizeof(bytes) - 1) + "\n",
            "Git batch payload mismatch");
    child.close_stdin();
    require(must(child.wait(timeout)).success(), "Git batch exit");
}

void neovim_embed(const fs::path& nvim) {
    temporary_directory workspace;
    auto child = must(cxxproc::spawn({.program = nvim, .args = {"--embed", "--headless", "-u", "NONE",
        "-i", "NONE", "--noplugin"}, .cwd = workspace.path, .err = cxxproc::redirect::inherit()}));
    cxxproc::buffered_reader output(child.take_stdout());
    for (unsigned char request_id : {1, 2}) {
        // Fixed MessagePack test frames: [0, id, "nvim_eval", ["6*7"]].
        char request[] = "\x94\x00\x01\xa9" "nvim_eval" "\x91\xa3" "6*7";
        request[2] = static_cast<char>(request_id);
        must(child.stdin_pipe().write_all(std::string_view(request, sizeof(request) - 1), timeout));
        std::array<std::byte, 5> reply{};
        require(must(output.read_exactly(reply, {.timeout = timeout})) &&
                reply == std::array{std::byte{0x94}, std::byte{1}, std::byte{request_id},
                                    std::byte{0xc0}, std::byte{42}}, "Neovim RPC response mismatch");
    }
    must(child.terminate());
    must(child.wait(timeout));
}

void symbolize(const fs::path& tool, const fs::path& nm, const fs::path& image) {
    const auto symbols = must(cxxproc::run({.program = nm, .args = {"-P", image.string()}}, {.timeout = timeout}));
    ensure_success(symbols);
    std::istringstream entries(symbols.out);
    std::string line;
    std::string address;
    while (std::getline(entries, line)) {
        std::istringstream fields(line);
        std::string name, type;
        if (fields >> name >> type && name == "cxxproc_external_symbol_fixture") {
            fields >> address;
            break;
        }
    }
    require(!address.empty(), "nm did not find the test symbol");
    auto child = must(cxxproc::spawn({.program = tool, .args = {"--obj", image.string(), "--no-inlines"},
                                     .err = cxxproc::redirect::inherit()}));
    cxxproc::buffered_reader output(child.take_stdout());
    for (int i = 0; i < 2; ++i) {
        must(child.stdin_pipe().write_all("0x" + address + "\n", timeout));
        const auto frame = must(output.read_until("\n\n", 4096, {.timeout = timeout}));
        require(frame.delimiter_found && text(frame.bytes).starts_with("cxxproc_external_symbol_fixture\n"),
                "llvm-symbolizer did not resolve the test function");
    }
    child.close_stdin();
    require(must(child.wait(timeout)).success(), "llvm-symbolizer exit");
}

#ifdef CXXPROC_TEST_EXTERNAL_PIPELINE
void binary_tools(const fs::path& cat, const fs::path& cmp) {
    temporary_directory workspace;
    const auto path = workspace.path / "payload.bin";
    {
        std::ofstream file(path, std::ios::binary);
        for (std::size_t i = 0; i < 1024 * 1024 + 17; ++i) file.put(static_cast<char>(i & 255));
        file.close();
        require(static_cast<bool>(file), "create binary payload");
    }
    const std::array stages{
        cxxproc::pipeline_stage{{.program = cat, .args = {path.string()}}},
        cxxproc::pipeline_stage{{.program = cmp, .args = {"-", path.string()}}}
    };
    require(must(cxxproc::pipeline(stages, {.timeout = timeout, .pipefail = true})).success(),
            "external binary pipeline changed the payload");
}
#endif

#ifdef CXXPROC_TEST_EXTERNAL_PTY
void interactive_shell(const fs::path& sh) {
    temporary_directory workspace;
    auto term = must(cxxproc::spawn_pty({.program = sh, .args = {"-i"}, .cwd = workspace.path,
        .env = {.inherit = false, .changes = {{"PS1", "cxxproc> "}, {"ENV", ""}, {"TERM", "dumb"}}}}));
    must(term.write_all("printf '\\n%s\\n' cxxproc-ready\n", timeout));
    std::string transcript;
    std::array<std::byte, 256> bytes{};
    const auto until = std::chrono::steady_clock::now() + timeout;
    while (!transcript.contains("\r\ncxxproc-ready\r\n") && transcript.size() < 4096) {
        const auto remaining = std::chrono::ceil<cxxproc::milliseconds>(until - std::chrono::steady_clock::now());
        require(remaining > 0ms, "interactive shell timeout");
        const auto n = must(term.read_some(bytes, remaining));
        if (!n) break;
        transcript.append(text(std::span(bytes).first(n)));
    }
    require(transcript.contains("\r\ncxxproc-ready\r\n"), "interactive shell did not respond");
    must(term.write_all("exit\n", timeout));
    require(must(term.wait(timeout)).success(), "interactive shell exit");
}
#endif

} // namespace

int main(int argc, char** argv) try {
    if (argc < 3 || cxxproc_external_symbol_fixture() != 42) return 2;
    const std::string_view mode(argv[1]);
    if (mode == "git" && argc == 3) git_batch(argv[2]);
    else if (mode == "neovim" && argc == 3) neovim_embed(argv[2]);
    else if (mode == "symbolizer" && argc == 4) symbolize(argv[2], argv[3], fs::absolute(argv[0]));
#ifdef CXXPROC_TEST_EXTERNAL_PIPELINE
    else if (mode == "binary" && argc == 4) binary_tools(argv[2], argv[3]);
#endif
#ifdef CXXPROC_TEST_EXTERNAL_PTY
    else if (mode == "shell" && argc == 3) interactive_shell(argv[2]);
#endif
    else return 2;
    return 0;
} catch (const std::exception& problem) {
    std::cerr << problem.what() << '\n';
    return 1;
}
