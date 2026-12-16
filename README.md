# cxxproc — a C++23 subprocess prototype

cxxproc is a standalone C++23 module library for starting and managing subprocesses on Linux and Windows. It supports one-shot command execution, persistent child processes, binary pipes, environment overrides, redirection, and cancellation. Optional modules provide iostream adapters, buffered reads, pipelines, and experimental terminal and asynchronous I/O support.

The project is a prototype for evaluating the API and its native backends. Linux has been tested and benchmarked. Windows tests have run with Clang, MinGW-w64, and Wine. Native Windows execution and MSVC builds remain pending. See the [design notes](docs/research.md) and [validation results](docs/validation.md).

## Run a command and capture its output

Use `run()` to launch a command, capture stdout and stderr, and wait for it to exit. This example requires Git on `PATH`.

```cpp
#include <chrono>
#include <iostream>
import cxxproc;

using namespace std::chrono_literals;

int main() {
    auto r = cxxproc::run({
        .program = "git",
        .args = {"--version"}
    }, {.timeout = 5s});

    if (!r) {
        std::cerr << r.error().message() << '\n';
        return 1;
    }

    std::cout << r->out;
    std::cerr << r->err;
    return r->success() ? 0 : 1;
}
```

An unsuccessful exit still produces a `completion`. Check `!r` for an operational error and `r->success()` for the command's exit status. Check `stdout_truncated`, `stderr_truncated`, and `output_incomplete` when you need complete output.

The `args` list starts after `argv[0]`. The library launches the executable directly and applies environment and working directory settings to the child. All three standard streams default to pipes. `run()` and `communicate()` close stdin after sending `input`, including when it is empty.

## Build

The validated Linux configuration for `import std` uses glibc 2.34 or later, Clang 23.1.2 with `clang-scan-deps`, CMake 4.5.1, and Ninja. GCC 14.2 was tested in Release with standard library headers. The declared CMake minimum is 3.28 and remains untested. Runtime dependencies are limited to the system libraries and the C++ standard library.

```sh
cmake -S . -B build -G Ninja -DCMAKE_BUILD_TYPE=Release -DCMAKE_CXX_COMPILER=clang++
cmake --build build -j
ctest --test-dir build --output-on-failure

./build/cxxproc_capture cmake --version
./build/cxxproc_interactive ./build/cxxproc_test_child
```

On Windows, use an MSVC developer terminal with CMake and Ninja available. This configuration is pending validation. The Windows target links against `bcrypt` and `advapi32`.

```powershell
cmake -S . -B build -G Ninja -DCMAKE_BUILD_TYPE=Release -DCMAKE_CXX_COMPILER=cl
cmake --build build
ctest --test-dir build --output-on-failure
```

To use a checkout under `external/cxxproc`, add it after defining your application target.

```cmake
add_subdirectory(external/cxxproc)
target_link_libraries(my_app PRIVATE cxxproc::cxxproc)
# Add this when importing cxxproc.iostream.
# target_link_libraries(my_app PRIVATE cxxproc::iostream)
```

| CMake option | Default | Effect |
|---|---|---|
| `CXXPROC_BUILD_IOSTREAM` | `ON` | Build the iostream adapters |
| `CXXPROC_BUILD_BUFFERED` | `ON` | Build the buffered reader |
| `CXXPROC_BUILD_PIPELINE` | `ON` | Build the pipeline module |
| `CXXPROC_BUILD_ASYNC` | `ON` | Build the experimental Linux reactor |
| `CXXPROC_BUILD_PTY` | `ON` | Build the experimental PTY/ConPTY module |
| `CXXPROC_BUILD_TESTS` | `ON` | Build the C++ integration tests |
| `CXXPROC_BUILD_EXTERNAL_TESTS` | `OFF` | Register tests for installed tools on native Linux |
| `CXXPROC_BUILD_BENCHMARKS` | `ON` | Build the benchmarks |
| `CXXPROC_BUILD_EXAMPLES` | `ON` | Build the examples |
| `CXXPROC_IMPORT_STD` | `AUTO` | Select the standard library module or header fallback |

### Use `import std`

With CMake 4.5 or later, the build uses the standard library's module manifest when available. If Clang cannot find `libstdc++.modules.json`, CMake compiles the [bundled interface](cmake/std.cppm) against the installed headers and includes its initializer in cxxproc. The interface comes from webcalendar and derives from libstdc++ 15.2. Available APIs depend on the installed headers. The MinGW build excludes C formatting and time wrappers that have internal linkage. See the accompanying [licenses](cmake/licenses/).

Set `-DCXXPROC_IMPORT_STD=ON` to require the module or `-DCXXPROC_IMPORT_STD=OFF` to use headers in the global module fragments. To reset a cached choice, configure with `-DCXXPROC_IMPORT_STD:STRING=AUTO`. CMake checks the manifest during configuration. An interface incompatible with the installed headers produces a build error.

The [import test](tests/import_std.cpp) uses `import std;` and `import cxxproc;` in one translation unit. See the [MinGW and Wine build](docs/validation.md#mingw-and-wine) for cross-compilation instructions.

## Environment and redirection

The next three examples take the path to the [test helper](tests/child.cpp) as their sole argument. To build the environment example on Linux, save it as `environment.cpp` at the repository root and add these lines to `CMakeLists.txt`.

```cmake
add_executable(environment environment.cpp)
target_link_libraries(environment PRIVATE cxxproc::cxxproc)
```

From the repository root, using the default [build configuration](#build), run the following commands.

```sh
cmake --build build --target environment cxxproc_test_child
./build/environment ./build/cxxproc_test_child
```

The helper's `env` mode prints the requested variables. The example replaces the contents of `cxxproc-env.log` in the current directory with `MODE=release` and `EMPTY_VALUE=`.

```cpp
#include <iostream>
import cxxproc;

int main(int argc, char** argv) {
    if (argc != 2) return 2;
    auto r = cxxproc::run({
        .program = argv[1],
        .args = {"env", "MODE", "EMPTY_VALUE"},
        .env = {.changes = {{"MODE", "release"}, {"EMPTY_VALUE", ""}}},
        .in = cxxproc::redirect::null(),
        .out = cxxproc::redirect::file("cxxproc-env.log"),
        .err = cxxproc::redirect::inherit()
    });
    if (!r) std::cerr << r.error().message() << '\n';
    return r && r->success() ? 0 : 1;
}
```

Use `std::nullopt` to unset an inherited variable and `""` to set an empty value. Relative redirection paths resolve against the child's working directory. All three standard streams support `inherit()`, `pipe()`, `null()`, and `file(path, append)`. Only stderr supports `to_stdout()`.

With `search_path=true`, a bare executable name is looked up in the child's effective `PATH` after environment overrides. An empty entry represents the child's working directory. If `PATH` is unset, bare-name lookup fails. Pass a path containing a directory component or set `search_path=false` to bypass lookup. Windows appends `.exe` to extensionless names and launches them directly, independently of `PATHEXT`.

Use `cxxproc::which(program, options)` to run the [same executable lookup](docs/evolution.md#e5--executable-discovery) without starting a process.

## Stream binary input and output

```cpp
#include <chrono>
#include <iostream>
#include <string_view>
import cxxproc;

using namespace std::chrono_literals;
using namespace std::string_view_literals;

int main(int argc, char** argv) {
    if (argc != 2) return 2;
    std::size_t received = 0;
    auto r = cxxproc::run({
        .program = argv[1],
        .args = {"echo"},
        .err = cxxproc::redirect::inherit()
    }, {
        .input = "A\0B"sv,
        .timeout = 5s,
        .capture_stdout = false,
        .on_output = [&](cxxproc::channel, auto bytes) {
            received += bytes.size();
        }
    });
    if (!r) {
        std::cerr << r.error().message() << '\n';
        return 1;
    }
    std::cout << received << " bytes\n";
    return r->success() && received == 3 ? 0 : 1;
}
```

Set each stream you want to observe to `pipe()`. The byte view is valid for the duration of the callback. A chunk can end anywhere, including partway through a line, message, or UTF-8 sequence. The callback runs on the calling thread, and I/O resumes when it returns.

The input storage must stay valid until the call returns. A sized `std::string_view` preserves embedded NUL bytes. Output is delivered byte for byte, including its original line endings and encoding.

## Keep a process open with iostreams

Use `spawn()` for a child that handles multiple requests. The helper's `lines` mode responds to each input line with the prefix `reply:`. Link this example against `cxxproc::iostream`.

```cpp
#include <chrono>
#include <iostream>
#include <string>
import cxxproc.iostream;

using namespace std::chrono_literals;

int main(int argc, char** argv) {
    if (argc != 2) return 2;
    auto child = cxxproc::spawn({
        .program = argv[1],
        .args = {"lines"},
        .err = cxxproc::redirect::inherit()
    });
    if (!child) {
        std::cerr << child.error().message() << '\n';
        return 1;
    }

    cxxproc::pipe_ostream input{child->take_stdin(), {.io_timeout = 2s}};
    cxxproc::pipe_istream output{child->take_stdout(), {.io_timeout = 2s}};

    for (auto message : {"hello", "again"}) {
        if (!(input << message << '\n' << std::flush)) return 1;
        std::string reply;
        if (!std::getline(output, reply)) return 1;
        std::cout << reply << '\n';
    }

    if (!input.finish()) return 1; // Send EOF so the child leaves its read loop.
    auto status = child->wait(2s);
    return status && status->success() ? 0 : 1;
}
```

The expected output is `reply:hello` and `reply:again` on separate lines. For a version that uses stream exceptions, see the [interactive example](examples/interactive.cpp).

For large simultaneous transfers, use `communicate()` or service all active channels concurrently in your own code. The stream adapters perform I/O on demand.

`pipe_istream` buffers 8 KiB by default. `pipe_ostream` is unbuffered by default. Set `buffer_size=8192` to batch small writes. `flush()` sends pending bytes and leaves stdin open. `finish()` and `close()` send pending bytes, close the endpoint, and report errors. The destructor closes the endpoint and discards pending bytes, so call `finish()` explicitly when using output buffering.

The stream adapters are non-movable and own their endpoints exclusively. After `take_*()`, the caller is responsible for servicing the transferred channel.

Use [`cxxproc.buffered`](docs/evolution.md#e2--buffered-reader) to read lines or frame binary messages with one deadline per operation. Use [`cxxproc.pipeline`](docs/evolution.md#e6--pipelines) to connect subprocesses directly through native pipes and collect each stage's status. For communication beyond the standard streams, see [additional channels](docs/evolution.md#e7--additional-channels).

## Process lifecycle and limits

A `process` owns its direct child. `wait()` waits for exit. `communicate()` also services the pipes it owns. Destroying a live process terminates it and collects its status. Set `.process_group = cxxproc::group::new_group` to opt in to [descendant management](docs/evolution.md#e4--process-groups-and-descendants).

[`shutdown()`](docs/evolution.md#e3--cooperative-and-forced-shutdown) drains owned output pipes while waiting for the child and can escalate to forced termination if configured. The `communicate()` timeout starts after spawn and covers the data exchange. Timeout or cancellation terminates the direct child or its opted-in group and returns any partial output. OS cleanup and callbacks can extend the elapsed time. A separate drain deadline bounds the wait after the child exits if a descendant still holds a pipe open.

The default capture limit is 8 MiB per stream and applies to bytes retained in memory. By default, excess output is discarded while draining continues. Choose `overflow_policy::terminate` to terminate the child when the limit is exceeded.

Set `collect_usage=true` in `command` to request [resource usage at exit](docs/evolution.md#e10--resource-usage-and-observability).

## Repository layout

| Path | Contents |
|---|---|
| `src/cxxproc.cppm` | Public API and contracts |
| `src/cxxproc_common.cpp` | Common operations, including `run()` and deadline-aware writes |
| `src/cxxproc_posix.cpp` | Linux module implementation unit |
| `src/cxxproc_windows.cpp` | Windows module implementation unit |
| `src/cxxproc.iostream.cppm` | Stream adapter interface and implementation |
| `tests/` | C++ subprocess fixtures and integration tests |
| `bench/` | C++ transport and stream benchmarks |
| [Design notes](docs/research.md) | Design decisions, sources, and alternatives |
| [Validation](docs/validation.md) | Test results and platform coverage |
| [Prototype evolution](docs/evolution.md) | API contracts, [optional external integrations](docs/evolution.md#optional-external-integrations), and [transport benchmarks](docs/evolution.md#transport-benchmarks) covering 16 B to 16 MiB |
