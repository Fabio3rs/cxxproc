# Prototype research and design decisions

These notes record the initial design research from December 13, 2026. This standalone report describes the original prototype snapshot.

## Goal

The prototype explores a small C++23 library for executing commands and exchanging data with tools such as compilers and converters. `command` describes a launch, `process` owns the child and its remaining endpoints, `communicate()` performs a finite exchange, and `run()` combines launch and communication. The separate iostream module adapts the same endpoints to existing C++ stream code.

## 1. Why the core works in bytes

Pipes carry byte streams. The consumer defines message boundaries, encodings, and line handling. The endpoints expose `read_some(span<byte>)` and `write_some(span<const byte>)`, both of which can transfer fewer bytes than requested. For a nonempty buffer, a successful read of zero bytes signals EOF. [Linux pipe(7)](https://man7.org/linux/man-pages/man7/pipe.7.html).

Operational errors use `std::expected<T, error>` with a native error code and operation context. A child that exits with status 17 has a valid completion, while a missing executable produces a launch error. The capture result distinguishes process termination, truncation, cancellation, and I/O errors.

## 2. Progress on three channels

Sending all input before reading output can deadlock if the child fills stdout before it reads stdin. Reading stdout to EOF before handling stderr can deadlock for the same reason. The `duplex` fixture fills both output channels before reading any input.

`communicate()` advances all three channels on the calling thread. It closes stdin after sending the input, drains stdout and stderr, and collects the exit status. It limits work per channel each round so the others can make progress and deadline or cancellation checks can run. It observes process exit and pipe EOF separately. The native wait can service several events with no worker thread per pipe. [poll(2)](https://man7.org/linux/man-pages/man2/poll.2.html), [WaitForMultipleObjects](https://learn.microsoft.com/en-us/windows/win32/api/synchapi/nf-synchapi-waitformultipleobjects).

## 3. Linux backend

The Linux backend uses `posix_spawn` with separate arguments and an explicit environment block. File actions configure standard descriptors, change the working directory, and close other inherited descriptors. The baseline is glibc 2.34. macOS, BSD, and musl would need dedicated support and validation. [Linux backend notes](docs/posix-notes.md), [posix_spawn(3)](https://man7.org/linux/man-pages/man3/posix_spawn.3.html), [glibc closefrom file action](https://sourceware.org/pipermail/glibc-cvs/2021q3/073654.html).

`pipe2(O_CLOEXEC)` limits accidental inheritance. Parent endpoints are nonblocking, and child endpoints retain blocking semantics. Internal descriptors stay above 2, even if the parent starts with standard descriptors closed. The I/O pump polls a pidfd when the kernel provides one and uses an eventfd to wake on cancellation. The stop callback is destroyed before the eventfd is closed. Without pidfd, the backend periodically checks whether the child has exited. [pipe(2)](https://man7.org/linux/man-pages/man2/pipe.2.html), [pidfd_open(2)](https://man7.org/linux/man-pages/man2/pidfd_open.2.html), [eventfd(2)](https://man7.org/linux/man-pages/man2/eventfd.2.html).

The writing thread temporarily masks `SIGPIPE`, preserves any previously pending signal, consumes a newly pending signal caused by a failed write, and restores its mask. This was tested with a pending signal and an initially unblocked mask. The per-write cost makes batching small writes worthwhile. Linux releases the descriptor even if `close()` reports `EINTR`, so the backend does not retry the close. [pthread_sigmask(3)](https://man7.org/linux/man-pages/man3/pthread_sigmask.3.html), [sigtimedwait(2)](https://man7.org/linux/man-pages/man2/sigtimedwait.2.html), [close(2)](https://man7.org/linux/man-pages/man2/close.2.html).

## 4. Windows backend

Local named pipes provide overlapped I/O on the parent's endpoints and synchronous I/O on the child's endpoints. An event per channel can be reused, and the channel, process, and cancellation events fit in one wait for the scope of a single `communicate()` call. [Windows backend notes](docs/windows-backend.md), [Anonymous Pipe Operations](https://learn.microsoft.com/en-us/windows/win32/ipc/anonymous-pipe-operations), [CreateNamedPipeW](https://learn.microsoft.com/en-us/windows/win32/api/namedpipeapi/nf-namedpipeapi-createnamedpipew).

After `CancelIoEx`, the library waits for completion before freeing the `OVERLAPPED` structure, event, or buffer. The low-level endpoint returns the transferred bytes if normal completion wins the race with cancellation. Native Windows testing is needed to establish that behavior on Windows itself. [CancelIoEx](https://learn.microsoft.com/en-us/windows/win32/api/ioapiset/nf-ioapiset-cancelioex).

`CreateProcessW` receives an explicit executable path and a mutable command line. Arguments and environment values are converted from UTF-8 to UTF-16. Paths use native `filesystem::path`. Arguments follow Microsoft CRT quoting rules. Callers must handle program-specific parsers and explicitly choose an interpreter for `.bat` and `.cmd` files. [CreateProcessW](https://learn.microsoft.com/en-us/windows/win32/api/processthreadsapi/nf-processthreadsapi-createprocessw), [CRT argument parsing](https://learn.microsoft.com/en-us/cpp/c-language/parsing-c-command-line-arguments?view=msvc-170).

`PROC_THREAD_ATTRIBUTE_HANDLE_LIST` restricts inheritance to explicitly listed handles. Internal named pipes use random names, a single instance, local access, and an ACL restricted to the effective user's SID. [UpdateProcThreadAttribute](https://learn.microsoft.com/en-us/windows/win32/api/processthreadsapi/nf-processthreadsapi-updateprocthreadattribute), [Named Pipe Security and Access Rights](https://learn.microsoft.com/en-us/windows/win32/ipc/named-pipe-security-and-access-rights).

## 5. Environment, working directory, and executable lookup

`environment` controls inheritance and applies edits in sequence. `nullopt` removes a key, and `""` sets an empty value. The parent's environment and working directory remain intact. The caller must coordinate operations that change this global state with calls that take a snapshot of it.

Lookup uses the child's effective `PATH`. Relative paths and empty `PATH` entries are interpreted against the child's working directory. Linux compares environment keys case-sensitively, while Windows compares them case-insensitively. Use absolute paths for the executable and working directory when lookup should be independent of ambient configuration.

## 6. iostream integration

The adapters implement `streambuf`. `underflow()` fills the read area and leaves the returned character unconsumed. `xsgetn()` and `xsputn()` can bypass an empty intermediate buffer for large transfers. Input uses 8 KiB plus a putback position. Output buffering is configurable and defaults to zero. [streambuf.virt.get](https://eel.is/c++draft/streambuf.virt.get), [streambuf.virt.put](https://eel.is/c++draft/streambuf.virt.put).

Each adapter owns a transferred endpoint and keeps a stable address. Separate streams can run on separate threads. Concurrent use of one stream needs external synchronization. `readsome()` reports data already in the adapter's buffer. [iostreams.threadsafety](https://eel.is/c++draft/iostreams.threadsafety), [streambuf.pub.get](https://eel.is/c++draft/streambuf.pub.get).

Native failures set stream state according to the exception mask and remain available through `last_error()`. Explicit finalization attempts to flush pending bytes, closes the endpoint, and returns an operational error when applicable. Destruction closes the endpoint and drops any bytes still buffered. The Windows adapter deliberately leaves `FlushFileBuffers` out of its implementation because it can wait for the child to consume data. [Adapter contract](docs/iostream.md), [ostream.cons](https://eel.is/c++draft/ostream.cons), [ostream.unformatted](https://eel.is/c++draft/ostream.unformatted), [FlushFileBuffers](https://learn.microsoft.com/en-us/windows/win32/api/fileapi/nf-fileapi-flushfilebuffers).

## 7. Performance and memory

Callbacks without capture let the pump reuse storage regardless of total output size. The kernel still copies data into the parent's buffer, and callbacks receive a borrowed view of each chunk. `io_options.buffer_size` sizes the parent's transfer buffer and defaults to 64 KiB. Pipe capacity is controlled separately by the OS.

The capture limit applies per stream. By default, the pump discards bytes beyond that limit while it continues draining and counting them. The caller can opt into termination on overflow. String capacity, transfer buffers, and allocator overhead all contribute to RSS. Direct file redirection bypasses the pump. Callbacks suit incremental processing, and string capture is convenient for small results.

See the [validation and measurements](#validation-and-measurements) below.

## 8. Lifecycle, deadlines, and failures

A process object owns the direct child by default. Its destructor closes owned endpoints, terminates the child if needed, and collects its status. OS cleanup may block. Reaping a child externally or using an incompatible `SIGCHLD` policy interferes with ownership.

The global timeout starts in `communicate()`, after opening redirections, resolving the program, and spawning the child. The result includes observed bytes and the completion reason. Blocking callbacks delay deadline checks.

When a descendant holds an output pipe open after the child exits, a separate drain deadline bounds the wait for EOF and sets `output_incomplete` on expiry. Descendant termination requires explicit group management. See [process groups and descendants](docs/evolution.md#e4--process-groups-and-descendants).

## 9. Existing libraries

Boost.Process v2 provides process management, argument and environment initializers, pipes, and cancellable asynchronous execution through Asio. It is an option for applications that already use Asio and manage multiple subprocesses. The prototype used it as an API reference. [Boost.Process v2](https://www.boost.org/doc/libs/latest/libs/process/doc/html/index.html).

libuv exposes `uv_spawn` with argument, environment, working directory, and stdio configuration tied to its event loop. Adopting libuv also adopts that execution model. [libuv process handles](https://docs.libuv.org/en/v1.x/process.html).

The prototype explores the trade-off between maintaining two native backends and offering a small, framework-independent API. Comparative performance against these libraries was outside the benchmark scope.

## 10. Follow-up work from the initial prototype

1. Validate native Windows builds with MSVC and optionally Clang-cl. Cover Unicode, case-insensitive environment keys, pending stdin data at close, and cancellation races.
2. Evaluate process groups on Linux and Job Objects on Windows for workloads that launch descendants.
3. Explore a shared execution context for multiple processes and integration with Asio, coroutines, or external schedulers.
4. Consider incremental input for data larger than a borrowed string or span. File redirection and manual endpoints provide existing alternatives.
5. Explore connecting subprocesses, adopting endpoints, and requesting graceful shutdown with explicit ownership.
6. Validate `import std` across toolchains. Standard library modules and BMIs depend on the compiler and configuration. [CMake C++ modules](https://cmake.org/cmake/help/latest/manual/cmake-cxxmodules.7.html).

# Validation and measurements

These results were recorded on December 13, 2026. Native Windows execution was pending in this snapshot.

## Baseline validation matrix

| Check | Result | Coverage |
|---|---|---|
| Linux Release with C++ modules | Passed | GCC 14.2, CMake 4.5.1, Ninja 1.13.2 |
| Process integration | 31 scenarios passed | Real child processes |
| Native Linux edge cases | 5 scenarios passed | Closed stdio, CLOEXEC, and SIGPIPE |
| iostream adapter | 8 scenarios passed | Buffering, binary I/O, EOF, errors, cancellation, and close |
| `capture` and `interactive` examples | Passed | CMake execution and the helper's `lines` protocol |
| ASan and UBSan | 44 scenarios passed | Temporary non-modular translation units, with an uninstrumented child fixture |
| LeakSanitizer | Pending | Disabled after a fatal ptrace incompatibility diagnostic |
| Windows cross-build and link | Passed | Clang 22.1.8 via Zig 0.17.1, `x86_64-windows-gnu`, temporary non-modular translation units |
| Native Windows runtime | Pending | Handle inheritance, overlapped I/O, cancellation races, and EOF |
| Modules with MSVC or Clang-cl | Pending | Native toolchain runs |
| `CXXPROC_IMPORT_STD=ON` | Pending | The baseline modular build used standard library headers in global module fragments |

The baseline used Linux 6.18.64 on x86-64 with glibc 2.41. CTest took about 0.79 s in the recorded run. See the [test log](docs/test-log-linux.txt).

## Behavior covered

- Empty stdin, delayed child reads after a final write and close, and binary transfers containing every byte value.
- A child that fills both output pipes before reading, with input larger than pipe capacity.
- Empty arguments, spaces, quotes, backslashes, and literal metacharacters.
- Nonzero exits, missing executables, and rejection of embedded NUL.
- Environment replacement and removal, empty values, working directory changes, and lookup against the child's effective `PATH`.
- Capture limits while draining, callbacks without capture, and termination on overflow.
- Deadlines for idle children and continuous producers, and cancellation with a stop token.
- Early child-side stdin close and SIGPIPE handling.
- Redirection to and from files, append mode, merged stderr, null devices, and inherited streams.
- Waiting without draining, cached status, manual I/O timeouts, and write-all deadlines.
- Cleanup after a callback exception, destruction, and move assignment.
- Bounded drain with a descendant holding a pipe open and stable descriptor counts over 25 repetitions.
- Closed parent descriptors 0, 1, and 2, inherited stdio marked CLOEXEC, and preservation of pending SIGPIPE, masks, and signal disposition.
- Stream formatting, `peek()`, `unget()`, large reads, request/response with flush, EOF versus error, broken pipes, writes after close, and error propagation from `finish()`.

The baseline compiled a Windows test for exit code 259, which also represents `STILL_ACTIVE`. Windows runtime execution was pending at that point. Unicode and case-insensitive environment behavior still need native validation.

## Module build

```sh
cmake -S . -B build -G Ninja -DCMAKE_BUILD_TYPE=Release
cmake --build build -j 4
ctest --test-dir build --output-on-failure
./build/cxxproc_capture cmake --version
./build/cxxproc_interactive ./build/cxxproc_test_child
```

GCC emitted a warning about attributes on `std::auto_ptr` while importing standard-library types. The project built with the normal warning settings.

## Sanitizers

GCC 14.2 produced an internal compiler error in `cp/module.cc:9476` while emitting the module interface with `-fsanitize=address,undefined`. The sanitizer run used temporary translation units generated by `tools/validation-amalgamation.cmake` from the same implementation, with `module` and `import` declarations removed. The modular Release build was validated separately.

```sh
cmake -DBACKEND=posix -DOUTPUT_DIR=build-validation \
  -P tools/validation-amalgamation.cmake

g++ -std=c++23 -O1 -g -fsanitize=address,undefined \
  -fno-omit-frame-pointer -pthread build-validation/process-tests.cpp \
  -o build-validation/process-tests
g++ -std=c++23 -O1 -g -fsanitize=address,undefined \
  -fno-omit-frame-pointer -pthread build-validation/iostream-tests.cpp \
  -o build-validation/iostream-tests
g++ -std=c++23 -O1 -g -fsanitize=address,undefined \
  -fno-omit-frame-pointer -pthread build-validation/posix-edge-tests.cpp \
  -o build-validation/posix-edge-tests

ASAN_OPTIONS=detect_leaks=0 ./build-validation/process-tests ./build/cxxproc_test_child
ASAN_OPTIONS=detect_leaks=0 ./build-validation/iostream-tests ./build/cxxproc_test_child
ASAN_OPTIONS=detect_leaks=0 ./build-validation/posix-edge-tests ./build/cxxproc_test_child
```

ASan and UBSan reported no invalid accesses or undefined behavior in the parent-side code during that run. LeakSanitizer was disabled and the child fixture was uninstrumented.

## Windows cross-compilation

The initial cross-build produced two PE32+ x86-64 test executables with the native dependencies linked in. It caught an ambiguous conversion involving `string_view` and `filesystem::path`, which was corrected before packaging.

```sh
cmake -DBACKEND=windows -DOUTPUT_DIR=build-cross-final \
  -P tools/validation-amalgamation.cmake

zig c++ -target x86_64-windows-gnu -std=c++23 -O2 \
  -Wall -Wextra -Wpedantic build-cross-final/process-tests.cpp \
  -lbcrypt -ladvapi32 -o build-cross-final/process-tests.exe

zig c++ -target x86_64-windows-gnu -std=c++23 -O2 \
  -Wall -Wextra -Wpedantic build-cross-final/iostream-tests.cpp \
  -lbcrypt -ladvapi32 -o build-cross-final/iostream-tests.exe
```

The installed Zig distribution was invoked as `python3 -m ziglang`. The library, fixture, and tests are C++.

## Output benchmark

```sh
./build/cxxproc_bench ./build/cxxproc_test_child 16 9
```

Each sample sends 16 MiB on stdout and 16 MiB on stderr, for a total of 32 MiB. Timing includes process creation, draining, and waiting. The callback path counts bytes, and the capture path retains them in strings. Each case has nine samples except the spawn case, which has 45. Every sample checks the byte counts and exit status. See [benchmark-linux.csv](docs/benchmark-linux.csv) for raw minima and p95 values.

| Path | Parent buffer | Median | Calculated throughput |
|---|---:|---:|---:|
| Callback without capture | 4 KiB | 33.684 ms | 950 MiB/s |
| Callback without capture | 64 KiB | 15.548 ms | 2,058 MiB/s |
| Callback without capture | 256 KiB | 14.162 ms | 2,260 MiB/s |
| String capture | 4 KiB | 62.280 ms | 514 MiB/s |
| String capture | 64 KiB | 29.536 ms | 1,083 MiB/s |
| String capture | 256 KiB | 26.206 ms | 1,221 MiB/s |

Spawning and waiting for a fixture that exits immediately, with three pipes configured, took a median of 1.400 ms including the executable's startup. The shared machine had no CPU affinity or frequency control. The callback case with a 64 KiB buffer had a p95 of 85.114 ms.

## iostream benchmark

```sh
./build/cxxproc_iostream_bench ./build/cxxproc_test_child
```

The small-write workload processes 4,096 records totaling 105,386 bytes.

| Path | Median |
|---|---:|
| `write_all()` with preformatted text | 1.581 ms |
| Repeated `operator<<`, unbuffered | 20.460 ms |
| Repeated `operator<<`, 8 KiB buffer | 1.605 ms |

Both `operator<<` cases format inside the timed region. Buffering reduced the median by a factor of about 12.7 for this workload. Text preparation for the preformatted case happens before timing starts. Large-block results varied considerably. See [benchmark methodology](docs/iostream-benchmark.md) and [raw results](docs/iostream-benchmark.csv).

## Remaining validation

1. Build and run the modular suite on native Windows with MSVC.
2. Stress overlapped cancellation and check that the final stdin write is preserved when the endpoint is closed.
3. Exercise Unicode paths, arguments, and environment values, including environment keys that differ in case.
4. Extend `import std` and module-source packaging checks across toolchains.
5. Validate the opt-in descendant-management contract on native Windows using applications that launch child processes.
