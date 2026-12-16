# Prototype research and design decisions

These notes record the initial design research from December 13, 2026. See [prototype evolution](evolution.md) for the experiments and API changes that followed.

## Goal

The prototype explores a small C++23 library for executing commands and exchanging data with tools such as compilers and converters. `command` describes a launch, `process` owns the child and its remaining endpoints, `communicate()` performs a finite exchange, and `run()` combines launch and communication. The separate iostream module adapts the same endpoints to existing C++ stream code.

## 1. Why the core works in bytes

Pipes carry byte streams. The consumer defines message boundaries, encodings, and line handling. The endpoints expose `read_some(span<byte>)` and `write_some(span<const byte>)`, both of which can transfer fewer bytes than requested. For a nonempty buffer, a successful read of zero bytes signals EOF. [Linux pipe(7)](https://man7.org/linux/man-pages/man7/pipe.7.html).

Operational errors use `std::expected<T, error>` with a native error code and operation context. A child that exits with status 17 has a valid completion, while a missing executable produces a launch error. The capture result distinguishes process termination, truncation, cancellation, and I/O errors.

## 2. Progress on three channels

Sending all input before reading output can deadlock if the child fills stdout before it reads stdin. Reading stdout to EOF before handling stderr can deadlock for the same reason. The `duplex` fixture fills both output channels before reading any input.

`communicate()` advances all three channels on the calling thread. It closes stdin after sending the input, drains stdout and stderr, and collects the exit status. It limits work per channel each round so the others can make progress and deadline or cancellation checks can run. It observes process exit and pipe EOF separately. The native wait can service several events with no worker thread per pipe. [poll(2)](https://man7.org/linux/man-pages/man2/poll.2.html), [WaitForMultipleObjects](https://learn.microsoft.com/en-us/windows/win32/api/synchapi/nf-synchapi-waitformultipleobjects).

## 3. Linux backend

The Linux backend uses `posix_spawn` with separate arguments and an explicit environment block. File actions configure standard descriptors, change the working directory, and close other inherited descriptors. The baseline is glibc 2.34. macOS, BSD, and musl would need dedicated support and validation. [Linux backend notes](posix-notes.md), [posix_spawn(3)](https://man7.org/linux/man-pages/man3/posix_spawn.3.html), [glibc closefrom file action](https://sourceware.org/pipermail/glibc-cvs/2021q3/073654.html).

`pipe2(O_CLOEXEC)` limits accidental inheritance. Parent endpoints are nonblocking, and child endpoints retain blocking semantics. Internal descriptors stay above 2, even if the parent starts with standard descriptors closed. The I/O pump polls a pidfd when the kernel provides one and uses an eventfd to wake on cancellation. The stop callback is destroyed before the eventfd is closed. Without pidfd, the backend periodically checks whether the child has exited. [pipe(2)](https://man7.org/linux/man-pages/man2/pipe.2.html), [pidfd_open(2)](https://man7.org/linux/man-pages/man2/pidfd_open.2.html), [eventfd(2)](https://man7.org/linux/man-pages/man2/eventfd.2.html).

The writing thread temporarily masks `SIGPIPE`, preserves any previously pending signal, consumes a newly pending signal caused by a failed write, and restores its mask. This was tested with a pending signal and an initially unblocked mask. The per-write cost makes batching small writes worthwhile. Linux releases the descriptor even if `close()` reports `EINTR`, so the backend does not retry the close. [pthread_sigmask(3)](https://man7.org/linux/man-pages/man3/pthread_sigmask.3.html), [sigtimedwait(2)](https://man7.org/linux/man-pages/man2/sigtimedwait.2.html), [close(2)](https://man7.org/linux/man-pages/man2/close.2.html).

## 4. Windows backend

Local named pipes provide overlapped I/O on the parent's endpoints and synchronous I/O on the child's endpoints. An event per channel can be reused, and the channel, process, and cancellation events fit in one wait for the scope of a single `communicate()` call. [Windows backend notes](windows-backend.md), [Anonymous Pipe Operations](https://learn.microsoft.com/en-us/windows/win32/ipc/anonymous-pipe-operations), [CreateNamedPipeW](https://learn.microsoft.com/en-us/windows/win32/api/namedpipeapi/nf-namedpipeapi-createnamedpipew).

After `CancelIoEx`, the library waits for completion before freeing the `OVERLAPPED` structure, event, or buffer. The low-level endpoint returns the transferred bytes if normal completion wins the race with cancellation. Native Windows testing is needed to establish that behavior on Windows itself. [CancelIoEx](https://learn.microsoft.com/en-us/windows/win32/api/ioapiset/nf-ioapiset-cancelioex).

`CreateProcessW` receives an explicit executable path and a mutable command line. Arguments and environment values are converted from UTF-8 to UTF-16. Paths use native `filesystem::path`. Arguments follow Microsoft CRT quoting rules. Callers must handle program-specific parsers and explicitly choose an interpreter for `.bat` and `.cmd` files. [CreateProcessW](https://learn.microsoft.com/en-us/windows/win32/api/processthreadsapi/nf-processthreadsapi-createprocessw), [CRT argument parsing](https://learn.microsoft.com/en-us/cpp/c-language/parsing-c-command-line-arguments?view=msvc-170).

`PROC_THREAD_ATTRIBUTE_HANDLE_LIST` restricts inheritance to explicitly listed handles. Internal named pipes use random names, a single instance, local access, and an ACL restricted to the effective user's SID. [UpdateProcThreadAttribute](https://learn.microsoft.com/en-us/windows/win32/api/processthreadsapi/nf-processthreadsapi-updateprocthreadattribute), [Named Pipe Security and Access Rights](https://learn.microsoft.com/en-us/windows/win32/ipc/named-pipe-security-and-access-rights).

## 5. Environment, working directory, and executable lookup

`environment` controls inheritance and applies edits in sequence. `nullopt` removes a key, and `""` sets an empty value. The parent's environment and working directory remain intact. The caller must coordinate operations that change this global state with calls that take a snapshot of it.

Lookup uses the child's effective `PATH`. Relative paths and empty `PATH` entries are interpreted against the child's working directory. Linux compares environment keys case-sensitively, while Windows compares them case-insensitively. Use absolute paths for the executable and working directory when lookup should be independent of ambient configuration.

## 6. iostream integration

The adapters implement `streambuf`. `underflow()` fills the read area and leaves the returned character unconsumed. `xsgetn()` and `xsputn()` can bypass an empty intermediate buffer for large transfers. Input uses 8 KiB plus a putback position. Output buffering is configurable and defaults to zero. [streambuf.virt.get](https://eel.is/c++draft/streambuf.virt.get), [streambuf.virt.put](https://eel.is/c++draft/streambuf.virt.put).

Each adapter owns a transferred endpoint and keeps a stable address. Separate streams can run on separate threads. Concurrent use of one stream needs external synchronization. `readsome()` reports data already in the adapter's buffer. [iostreams.threadsafety](https://eel.is/c++draft/iostreams.threadsafety), [streambuf.pub.get](https://eel.is/c++draft/streambuf.pub.get).

Native failures set stream state according to the exception mask and remain available through `last_error()`. Explicit finalization attempts to flush pending bytes, closes the endpoint, and returns an operational error when applicable. Destruction closes the endpoint and drops any bytes still buffered. The Windows adapter deliberately leaves `FlushFileBuffers` out of its implementation because it can wait for the child to consume data. [Adapter contract](iostream.md), [ostream.cons](https://eel.is/c++draft/ostream.cons), [ostream.unformatted](https://eel.is/c++draft/ostream.unformatted), [FlushFileBuffers](https://learn.microsoft.com/en-us/windows/win32/api/fileapi/nf-fileapi-flushfilebuffers).

## 7. Performance and memory

Callbacks without capture let the pump reuse storage regardless of total output size. The kernel still copies data into the parent's buffer, and callbacks receive a borrowed view of each chunk. `io_options.buffer_size` sizes the parent's transfer buffer and defaults to 64 KiB. Pipe capacity is controlled separately by the OS.

The capture limit applies per stream. By default, the pump discards bytes beyond that limit while it continues draining and counting them. The caller can opt into termination on overflow. String capacity, transfer buffers, and allocator overhead all contribute to RSS. Direct file redirection bypasses the pump. Callbacks suit incremental processing, and string capture is convenient for small results.

See the [validation results](validation.md), [raw output benchmark](benchmark-linux.csv), and [iostream benchmark](iostream-benchmark.md).

## 8. Lifecycle, deadlines, and failures

A process object owns the direct child by default. Its destructor closes owned endpoints, terminates the child if needed, and collects its status. OS cleanup may block. Reaping a child externally or using an incompatible `SIGCHLD` policy interferes with ownership.

The global timeout starts in `communicate()`, after opening redirections, resolving the program, and spawning the child. The result includes observed bytes and the completion reason. Blocking callbacks delay deadline checks.

When a descendant holds an output pipe open after the child exits, a separate drain deadline bounds the wait for EOF and sets `output_incomplete` on expiry. Descendant termination requires explicit group management. See [process groups and descendants](evolution.md#e4--process-groups-and-descendants).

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

See [prototype evolution](evolution.md) for the implementation and validation status of this work.
