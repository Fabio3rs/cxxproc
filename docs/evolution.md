# Prototype evolution

## E0 — Baseline

The baseline used commit `b637e61`, Linux Release, Clang 23.1.2, `CXXPROC_IMPORT_STD=ON`, and the bundled libstdc++ interface. Four CTest targets passed in 0.76 s. This run reused the existing C++ benchmarks and measured Linux only.

```sh
cmake -S . -B build-baseline -G Ninja -DCMAKE_BUILD_TYPE=Release \
  -DCMAKE_CXX_COMPILER=clang++ -DCXXPROC_IMPORT_STD=ON
cmake --build build-baseline -j4
ctest --test-dir build-baseline --output-on-failure
cd build-baseline
./cxxproc_bench ./cxxproc_test_child 16 9
./cxxproc_iostream_bench ./cxxproc_test_child
```

| Scenario | Samples | Median (ms) | p95 (ms) |
|---|---:|---:|---:|
| Spawn and wait with three pipes | 45 | 1.018 | 1.166 |
| Callback, 32 MiB, 4 KiB buffer | 9 | 20.274 | 21.944 |
| Callback, 32 MiB, 64 KiB buffer | 9 | 10.799 | 12.481 |
| Callback, 32 MiB, 256 KiB buffer | 9 | 8.931 | 20.140 |
| Capture, 32 MiB, 4 KiB buffer | 9 | 45.221 | 49.348 |
| Capture, 32 MiB, 64 KiB buffer | 9 | 30.338 | 31.146 |
| Capture, 32 MiB, 256 KiB buffer | 9 | 30.102 | 32.107 |

For 16 MiB, the iostream benchmark medians were 5.851 ms for direct writes, 6.311 ms for unbuffered stream writes, and 5.886 ms with an 8 KiB stream buffer. For 105,386 bytes of records, the medians were 1.003 ms for preformatted data, 51.126 ms for unbuffered insertions, and 1.455 ms with an 8 KiB buffer. Each median covers five samples including spawn and wait. The iostream benchmark does not calculate p95 or p99.

## Core contracts

- Each process and endpoint has one owner. Move assignment cleans up the previously owned resource. Destruction terminates and reaps an owned child. Transferred endpoints live with their new owners.
- Operations on one object require external synchronization, including move and destruction. Distinct endpoints can be serviced in parallel. Capture callbacks run on the calling thread and must return without reentering the process.
- `wait()` leaves the pipe endpoints and child ownership intact on timeout or cancellation. `communicate()` sends input, closes stdin, drains owned output pipes, and reaps the child. It preserves observed output on timeout or cancellation. Descendants holding pipes open are subject to a separate drain deadline.
- With a nonempty destination, a successful zero-byte read indicates EOF. Reads and writes can make partial progress. `write_all()` uses a single deadline, and `write_some()` exposes progress to the caller. An unexpected child exit can leave unread output and cause a subsequent write to fail.
- Linux masks write-induced SIGPIPE on the writing thread and preserves a previously pending signal. Linux file actions and the Windows handle list restrict inheritance. Windows waits for overlapped I/O to finish after cancellation before releasing its storage.

See the [research](research.md), [Linux backend](posix-notes.md), [Windows backend](windows-backend.md), and [iostream](iostream.md) notes for details.

## API references

- Boost.Process v2 integrates I/O and process waits with Asio executors. [Boost.Process v2](https://www.boost.org/doc/libs/latest/libs/process/doc/html/index.html).
- Python's `Popen.communicate()` provides a finite exchange. At timeout, Python leaves termination to the caller. cxxproc's pump terminates the child and returns partial output. [Python subprocess](https://docs.python.org/3/library/subprocess.html).
- Rust exposes child stream ownership with `Option::take()` and closes stdin when waiting. cxxproc leaves stdin alone in `wait()` and cleans up owned processes at destruction. [Rust Child](https://doc.rust-lang.org/std/process/struct.Child.html).
- QProcess connects one process's stdout to another's stdin and integrates with the Qt event loop. Direct connections informed the pipeline design. [QProcess](https://doc.qt.io/qt-6/qprocess.html).

## Implementation sequence

The plan started with explicit native ownership, a reusable buffered reader, and cooperative shutdown using the existing I/O pump. Next came opt-in descendant management and shared executable lookup. Pipelines and additional channels reused native redirection and required tests for partial launches, descriptor collisions, and selective inheritance. The final experiments covered epoll and IOCP approaches, PTY and ConPTY, and operating-system resource metrics. Each step used C++ fixtures and CTest, with Native Lab for sanitizer, socket, and MinGW-w64/Wine runs.

## E1 — Native interoperability

`native_handle()` borrows the Linux descriptor or Win32 `HANDLE`, represented as `void*` in the public interface. The borrow ends when the owning object closes, moves, releases, or destroys the resource. On Linux the process handle is a pidfd when available and closes when the child is reaped. On Windows the handle remains available while owned, including after a wait. The process object is responsible for collecting its child's status.

`release()` transfers responsibility for closing an endpoint. `adopt()` consumes the supplied resource even if validation fails. Supply the correct end of a unidirectional pipe, with exclusive ownership and no outstanding operations. On Linux adoption validates direction and sets `FD_CLOEXEC` and `O_NONBLOCK`. Duplicates sharing the same open file description also see the nonblocking flag. On Windows adoption disables inheritance and requires a byte-mode pipe opened with `FILE_FLAG_OVERLAPPED`. Cached EOF state and the adapter's internal event stay with the original wrapper.

Native Lab passed four Linux Clang ASan/UBSan targets and three Clang MinGW-w64/Wine targets. The common test exchanges bytes through released and adopted endpoints. Linux also writes through a borrowed descriptor with `write(2)` and verifies descriptor flags and cleanup after rejected adoption.

## E2 — Buffered reader

Link `cxxproc::buffered` and import `cxxproc.buffered`. A `buffered_reader` takes ownership of a `pipe_reader`, reuses its storage, and allows the native read size to be set. Disable the module with `CXXPROC_BUILD_BUFFERED=OFF`.

- `read_some(span)` copies into the destination and returns zero at EOF or for an empty destination.
- `read_exactly(span)` returns `true` when the destination is full. Early EOF returns `false`, leaves the destination intact, and makes the partial bytes available through `peek()`.
- `read_until(delimiter, max_bytes)` consumes the delimiter and returns the preceding payload. The limit includes the delimiter. Reaching that limit without finding the delimiter returns `message_size`. EOF below the limit returns the remaining payload with `delimiter_found=false`. `read_line()` uses LF and preserves CR.
- `read_all(max_bytes)` reads through EOF. It may read one extra byte to detect overflow and preserves that byte with the rest if it returns an error.
- `available()`, `peek()`, and `consume()` operate on buffered bytes. `consume()` discards at most what is available. Views last until the next read, move, or destruction. Delimiters and destination buffers must refer to storage outside the reader.

Errors preserve bytes already read for inspection, consumption, or retry. An incremental prefix-table search handles multibyte delimiters split across native reads and preserves NUL bytes. Each operation uses one deadline and accepts a stop token. The caller coordinates other channels and can write through `write_all()` or a buffered iostream adapter.

Five Linux Release targets with `import std`, four with headers, five Linux ASan/UBSan targets, and four MinGW-w64/Wine targets passed.

## E3 — Cooperative and forced shutdown

On Linux, `interrupt()`, `request_exit()`, and `terminate()` send SIGINT, SIGTERM, and SIGKILL to the direct child or its opted-in group. The direct-child path uses pidfd when available. [pidfd_send_signal(2)](https://man7.org/linux/man-pages/man2/pidfd_send_signal.2.html).

On Windows, `terminate()` uses `TerminateProcess` for a direct child. Cooperative operations on an active child return `operation_not_supported`. CTRL+BREAK requires a group created with `CREATE_NEW_PROCESS_GROUP` sharing the caller's console, and reaches members of that group sharing the console. The prototype's process API also supports console-free launches. [GenerateConsoleCtrlEvent](https://learn.microsoft.com/en-us/windows/console/generateconsolectrlevent).

By default, `shutdown()` closes owned stdin, waits up to `grace_period`, then requests cooperative exit if the child is still active. It waits up to `terminate_after` even if cooperative exit is unsupported. At the end of this second wait, `force=true` permits forced termination and reaping. With the default `force=false`, expiry returns `timed_out` and leaves the child owned. Subsequent destruction follows the regular ownership contract.

During both waits, the pump drains, counts, and discards owned stdout and stderr. It uses the same post-exit drain deadline as `communicate()`. Callers that took endpoints must supply EOF or drain those channels themselves. OS cleanup can outlast the configured deadlines.

Five Linux Release targets with `import std`, four with headers, five Linux ASan/UBSan targets, and four MinGW-w64/Wine targets passed. The shutdown fixture sends 1 MiB to each output before reading stdin.

## E4 — Process groups and descendants

Set `.process_group = cxxproc::group::new_group` on `command` to associate a private group with one spawned child. By default the process owns the direct child only. Group identifiers remain private so callers cannot accidentally use an identifier after the OS recycles it.

Linux uses `POSIX_SPAWN_SETPGROUP` to make the child group leader before exec. Signal operations then address the group. `waitid(WNOWAIT)` observes the leader's exit without releasing its PID. The library sends SIGKILL to remaining members before reaping the leader and guards against signaling the parent's current group. The application must leave reaping to the owning process and keep the parent outside the managed group. Descendants can escape by changing groups or sessions. [posix_spawn(3)](https://man7.org/linux/man-pages/man3/posix_spawn.3.html), [waitid(2)](https://man7.org/linux/man-pages/man2/waitpid.2.html).

Windows creates a private Job Object with `JOB_OBJECT_LIMIT_KILL_ON_JOB_CLOSE`, assigns the suspended child, and resumes it only after successful assignment. Incompatible limits on an ancestor job can prevent launch. The library does not request breakaway, and coverage depends on how descendants are created and on ancestor job rules. Console groups are independent of jobs. [Job Objects](https://learn.microsoft.com/en-us/windows/win32/procthread/job-objects).

Destruction and forced paths in `communicate()` or `shutdown()` terminate the opted-in group. A successful wait reaps the leader and initiates cleanup of remaining members. The returned status belongs to the leader and can indicate success while group members are still exiting. On Linux, the library reaps its direct child only. Timeout or cancellation of `wait()` preserves ownership while the leader is active, as does a shutdown timeout without permission to force termination.

Five Linux Release targets with `import std`, four with headers, five Linux ASan/UBSan targets, and four MinGW-w64/Wine targets passed. Tests observed EOF on pipes held by descendants after the leader exited, on destruction, and after forced shutdown.

## E5 — Executable discovery

`cxxproc::which(program, options)` uses the same resolver as `spawn()`. Options include `cwd`, `env`, and `search_path`. Empty PATH entries refer to the effective working directory. An explicit path or `search_path=false` bypasses search. For those direct paths, `which()` checks the candidate, while `spawn()` passes it to the operating system.

Linux verifies that a candidate is a regular file and checks effective execute permission with `faccessat`. Windows applies the `.exe` suffix where needed and checks execute access with `CreateFileW`. Lookup continues after an inaccessible candidate and reports an access error if it finds no usable candidate. File replacement, environment changes, execution policy, and loader validation can affect a later launch. [faccessat(2)](https://man7.org/linux/man-pages/man2/access.2.html), [CreateFileW](https://learn.microsoft.com/en-us/windows/win32/api/fileapi/nf-fileapi-createfilew).

Five Linux Release targets with `import std`, four with headers, five Linux ASan/UBSan targets, and four MinGW-w64/Wine targets passed. Cases cover unset and empty PATH, working directories, disabled search, explicit paths, Windows suffixes, and missing or inaccessible candidates.

## E6 — Pipelines

Link `cxxproc::pipeline` and import `cxxproc.pipeline`. `pipeline(span<pipeline_stage>, options)` runs an ordered sequence of commands, including commands assembled at runtime. A blocking native pipe connects each producer's stdout directly to the next consumer's stdin. The parent closes its copies as soon as possible.

The first stage receives `options.input`. Final stdout and each stage's stderr can be captured subject to their stream limits. Set a stage's `capture_stderr=false` to drain and discard, or use its command redirection to inherit, merge, write to a file, or route to the OS null device. Merging stderr into an intermediate stdout sends it to the next stage. Redirections that conflict with an intermediate connection are rejected.

The pipeline reuses one `communicate()` pump per stage. The caller runs the last pump and temporary threads run the others. Intermediate bytes stay in the native pipes. One global deadline starts before the first spawn, and each pump gets the remaining time. Timeout and cancellation stop every stage. A launch already in progress can finish before cancellation is observed. Launch failures close pipes and reap children already started. A spawn error carries the stage index.

The result contains one `completion` per stage. The default policy uses the final stage's status. `pipefail` selects the last failed stage. Transport errors and timeouts affect the overall result under either policy. An early consumer exit produces SIGPIPE/EPIPE on Linux or a pipe write error on Windows.

`native_pipe::create()` owns two blocking endpoints. `redirect::from_native(handle)` borrows an endpoint until spawn returns. The backend duplicates the resource and attaches the copy to the child. Supply an endpoint matching the direction and I/O mode expected by the child. On Windows the duplicate enters the selective inheritance list.

Six Linux Release targets, five Linux header targets, six Linux ASan/UBSan targets, and five MinGW-w64/Wine targets passed. All four configurations passed the test that compares every byte after three stages.

## E7 — Additional channels

On Linux, set `command::extra_descriptors` to `{source, target}` pairs with unique targets at or above 3. Sources are duplicated before any target is assigned, so cycles and duplicate sources are supported. Spawn file actions close the gaps between targets and call `closefrom` after the last one. Low target numbers reduce the size of these ranges. The OS must be able to allocate staging descriptors above the highest target.

On Windows, set `command::extra_handles` to `{source, variable}` pairs. Only authorized duplicates enter the inheritance list. The child reads the decimal value from the named environment variable, parses it as `uintptr_t`, then converts it to `HANDLE`. UTF-8 variable names are compared case-insensitively. `PATH` and collisions with existing keys or other entries are rejected. A child that needs a CRT file descriptor must create it locally and follow the CRT's ownership rules. The parent retains the original handles and flags. [PROC_THREAD_ATTRIBUTE_HANDLE_LIST](https://learn.microsoft.com/en-us/windows/win32/api/processthreadsapi/nf-processthreadsapi-updateprocthreadattribute).

Keep sources alive until spawn returns, then close the parent copies of endpoints used only by the child. `communicate()` services owned standard streams. The caller coordinates extra channels and their protocol. A Linux socket can provide both directions using a single descriptor, as verified with `socketpair` and TCP loopback. Use two `native_pipe` objects for separate directions on both platforms. [socketpair(2)](https://man7.org/linux/man-pages/man2/socketpair.2.html).

Native Lab passed seven Linux ASan/UBSan targets and six Linux header targets, including TCP loopback, and five MinGW-w64/Wine targets. Local Linux Release passed six targets and skipped loopback due to sandbox socket restrictions.

## E8 — Experimental Linux reactor

Link `cxxproc::async` and import `cxxproc.async` on Linux. The module is controlled by `CXXPROC_BUILD_ASYNC`. One `async_loop` services multiple children and endpoints with epoll on the calling thread. `async_read_some`, `async_write_some`, and `async_wait` take completion callbacks. `run_one()` waits and dispatches one callback. An external event loop can watch the borrowed epoll descriptor, schedule a wakeup for `next_deadline()`, and call `poll_one()` until it returns `false` on each wakeup. [epoll(7)](https://man7.org/linux/man-pages/man7/epoll.7.html).

The reactor uses absolute `steady_clock` deadlines and wakes via eventfd when another thread requests stop. Deadline expiry and cancellation end the operation and leave the process owned by the caller. Keep borrowed buffers, endpoints, and processes alive and stationary until the operation completes. Drive the reactor from one thread at a time. Callbacks may schedule new operations. Destruction unregisters pending operations and drops their callbacks. Each write reports progress so the caller can resubmit the remainder under backpressure.

Process waits use pidfd and `try_wait()`. If the backend has no pidfd, including after the child is reaped, the async wait reports `operation_not_supported`. The synchronous backend retains its fallback. [pidfd_open(2)](https://man7.org/linux/man-pages/man2/pidfd_open.2.html).

### Alternatives evaluated

- A coroutine adapter could resume a `coroutine_handle` on completion. It would need rules for frame ownership, unregistration when the frame is destroyed, and executor selection. Completion callbacks allow external scheduling experiments now.
- Asio consumers can register duplicated or transferred POSIX descriptors with their `io_context`. Keep one reader per pipe and let cxxproc reap the child. [Boost.Asio stream descriptors](https://www.boost.org/doc/libs/latest/doc/html/boost_asio/overview/posix/stream_descriptor.html).
- Windows overlapped endpoints could use IOCP. Each buffer and `OVERLAPPED` would have to survive until completion is dequeued, including after `CancelIoEx`. A thread-pool wait could post process-exit events to the same port. Integration would need to coordinate that dispatcher with the core's existing completions. [I/O completion ports](https://learn.microsoft.com/en-us/windows/win32/fileio/i-o-completion-ports).

### Initial benchmark

```sh
cmake --build build --target cxxproc_async_bench cxxproc_test_child
./build/cxxproc_async_bench ./build/cxxproc_test_child 21
```

Linux Release used Clang 23.1.2 and `import std`. Each child emits 64 KiB on each output. Timing starts after spawn and includes setup, draining, and reaping. The comparison uses a reactor on one thread or one `communicate()` thread per child, both with 16 KiB buffers. Each case uses one warmup and 21 samples. The p99 is the maximum at that sample count.

| Method | Children | Median (ms) | p95 (ms) | p99 (ms) |
|---|---:|---:|---:|---:|
| epoll | 1 | 0.996 | 1.075 | 1.087 |
| threads | 1 | 1.008 | 1.108 | 1.142 |
| epoll | 8 | 0.988 | 1.109 | 1.183 |
| threads | 8 | 1.041 | 1.124 | 1.139 |
| epoll | 32 | 2.539 | 2.882 | 2.927 |
| threads | 32 | 1.105 | 1.262 | 1.283 |

At 32 children, parallel draining was faster in this run. The prototype dispatches one completion per call and registers the descriptor again for each read. The benchmark includes those costs and OS scheduling. CPU and memory were outside the scope of this measurement.

Native Lab passed eight Linux ASan/UBSan targets and seven with headers. Local Linux Release passed seven targets and skipped the TCP test because of socket restrictions. Five portable targets ran with MinGW-w64 and Wine.

## E9 — Experimental interactive terminals

Link `cxxproc::pty` and import `cxxproc.pty`. `spawn_pty(command, {.columns = 120, .rows = 40})` creates a move-only `terminal` with `read_some()`, `write_all()`, `resize()`, `wait()`, and `terminate()`. The terminal owns all three standard streams and rejects explicit stdio redirections. Launch reuses the core's executable, environment, and inheritance handling.

On Linux, the child starts in a new session and opening the slave PTY through spawn file actions assigns its controlling terminal before exec. The default line discipline includes echo and signals such as SIGINT from the interrupt character. `raw=true` applies `cfmakeraw` initially. The child can set its own modes afterward. `resize()` uses `TIOCSWINSZ`, allowing the kernel to send SIGWINCH to the foreground group. A master read returning `EIO` after the last slave closes is translated to EOF. [pty(7)](https://man7.org/linux/man-pages/man7/pty.7.html).

On Windows, the module loads ConPTY if the OS exposes it. Two pipes provide synchronous ends for ConPTY and overlapped ends for the host. A pseudoconsole attribute in STARTUPINFOEX attaches the child. `ResizePseudoConsole` handles resize. `raw=true` returns `operation_not_supported`. The console application manages its own modes. [Creating a pseudoconsole session](https://learn.microsoft.com/en-us/windows/console/creating-a-pseudoconsole-session).

Terminal output can include echo, translated line endings, UTF-8, and VT sequences. The consumer interprets the bytes and services output during large writes. `wait()` waits for the child without draining. On Windows, the pseudoconsole stays open until terminal destruction, so use deadlines and a protocol-level completion condition when reading. The host closes its I/O ends first on destruction because versions before Windows 11 24H2 can block during pseudoconsole close if output remains open and undrained. [ClosePseudoConsole](https://learn.microsoft.com/en-us/windows/console/closepseudoconsole).

Linux tests verified a controlling terminal, initial dimensions and resize, Ctrl+C delivering SIGINT, raw mode, and EOF. Native Lab passed nine Linux ASan/UBSan targets and eight with headers. Local Linux Release passed eight targets and skipped loopback due to sandbox restrictions.

MinGW-w64 compiled ConPTY, and the five non-terminal targets passed on Wine. Wine 9.0 launched the child with stdio outside the pseudoconsole. The fixture's console query failed even with a virtual X server. The test records this specific Wine condition as skipped. Native Windows ConPTY remains unverified. [Wine bug 58967](https://list.winehq.org/hyperkitty/list/wine-bugs%40list.winehq.org/thread/GZFPUCWW2VYIUH7BSBZT7BJ47H6RM7SW/).

## E10 — Resource usage and observability

Set `command{.collect_usage = true}` to collect a sample when the child exits and is reaped. It is available through `process::usage()` and `completion::usage`, including results from `run()`, `communicate()`, and `shutdown()`. The sample is absent before exit is observed or when disabled. Unavailable metrics are empty. Elapsed time uses `steady_clock` from the OS creation call to observed exit. This includes creation and can include time after the child has already exited.

Linux `wait4()` returns user and kernel CPU time, peak RSS converted from KiB to bytes, and block input and output operation counts. The kernel can include usage from descendants reaped by the child. The sample describes the child rather than the process group. Block I/O counts are operations and omit some I/O, including pipe traffic. [wait4(2)](https://man7.org/linux/man-pages/man2/wait4.2.html), [getrusage(2)](https://man7.org/linux/man-pages/man2/getrusage.2.html).

Windows queries the leader with `GetProcessTimes`, `K32GetProcessMemoryInfo`, and `GetProcessIoCounters`. Peak working set may be unavailable after exit. For a Job Object, the library tries to capture aggregate CPU and I/O immediately before closing the job and records its active member count. The aggregate includes exited members and can omit usage during final cleanup. Linux and Windows I/O fields come from different OS counters. [GetProcessMemoryInfo](https://learn.microsoft.com/en-us/windows/win32/api/psapi/nf-psapi-getprocessmemoryinfo), [Job Object accounting](https://learn.microsoft.com/en-us/windows/win32/api/winnt/ns-winnt-jobobject_basic_and_io_accounting_information).

### Priority, affinity, and limits

| Resource | Linux | Windows |
|---|---|---|
| Priority | `setpriority` with nice semantics and OS permissions | Priority class at spawn or `SetPriorityClass` |
| CPU affinity | `sched_setaffinity` is per thread and subject to cpuset restrictions | `SetProcessAffinityMask` or processor group APIs |
| Memory | `RLIMIT_AS` bounds address space, and `memory.max` bounds memory in a delegated cgroup | Per-process or per-job committed memory limits |
| CPU time | `RLIMIT_CPU` sets a per-process budget, and `cpu.max` bounds a cgroup's CPU rate | Per-process or per-job user time limits and separate rate control |
| Process count | `RLIMIT_NPROC` counts tasks by real UID, and `pids.max` limits tasks in a cgroup | A job's `ActiveProcessLimit` caps active processes |

Resource controls remain design research. A post-spawn Linux change allows the child to run before a limit takes effect. Applying limits earlier would require a pre-exec launch mechanism or delegated cgroup integration. Windows suspended creation can apply job limits before `ResumeThread`, subject to inherited restrictions and permissions. The implemented metrics use exit-time queries without sampling threads. [setpriority(2)](https://man7.org/linux/man-pages/man2/setpriority.2.html), [sched_setaffinity(2)](https://man7.org/linux/man-pages/man2/sched_setaffinity.2.html), [getrlimit(2)](https://man7.org/linux/man-pages/man2/getrlimit.2.html), [cgroup v2](https://docs.kernel.org/admin-guide/cgroup-v2.html), [SetPriorityClass](https://learn.microsoft.com/en-us/windows/win32/api/processthreadsapi/nf-processthreadsapi-setpriorityclass), [SetProcessAffinityMask](https://learn.microsoft.com/en-us/windows/win32/api/winbase/nf-winbase-setprocessaffinitymask), [Job Object basic limits](https://learn.microsoft.com/en-us/windows/win32/api/winnt/ns-winnt-jobobject_basic_limit_information), [Job Object extended limits](https://learn.microsoft.com/en-us/windows/win32/api/winnt/ns-winnt-jobobject_extended_limit_information).

Tests verified opt-in collection, CPU and RSS on Linux, stability across repeated waits, and separate leader and job accounting. Wine 9.0 did not provide combined job accounting. The basic accounting fallback observed a still-active descendant and left group I/O metrics empty. Native Lab passed nine Linux ASan/UBSan targets, eight with headers, and five with MinGW-w64 and Wine. The ConPTY skip is described in E9.

## Optional external integrations

Enable `CXXPROC_BUILD_EXTERNAL_TESTS` in a native Linux build. CMake detects installed tools, registers the available cases with the CTest label `external`, and requires the buffered module. Pipeline and PTY cases require their respective modules. The suite can be built with `CXXPROC_BUILD_TESTS=OFF`.

```sh
cmake -S . -B build -DCXXPROC_BUILD_EXTERNAL_TESTS=ON
cmake --build build --target cxxproc_external_tools
ctest --test-dir build -L external --output-on-failure
```

| Tool | Check |
|---|---|
| Git | `cat-file --batch-command` handles `info` and `contents` in one session for a temporary blob containing NUL. |
| Neovim | `--embed --headless` responds to two `nvim_eval` calls using fixed MessagePack test frames, with plugins disabled. |
| LLVM | `nm` looks up a function address. Two lookups are validated against the same `llvm-symbolizer` child. |
| `cat` and `cmp` | A native pipeline compares a file containing all 256 byte values. |
| Interactive shell | `sh -i` receives a command through the PTY, emits a response distinguishable from the terminal echo, and exits on `exit`. |

The tests launch each tool directly. The terminal test explicitly selects a shell as its child executable. Protocol fixtures live in `tests/external_tools.cpp`. [Git cat-file](https://git-scm.com/docs/git-cat-file), [Neovim API](https://neovim.io/doc/user/api.html), [llvm-symbolizer](https://llvm.org/docs/CommandGuide/llvm-symbolizer.html).

All five external cases passed on Linux Release and in Native Lab under ASan/UBSan and with headers. Including the core suite, Native Lab passed 14 sanitizer targets and 13 header targets. A standalone Linux build also ran all five with `CXXPROC_BUILD_TESTS=OFF`.

## Transport benchmarks

```sh
cmake --build build --target cxxproc_transport_bench cxxproc_test_child
./build/cxxproc_transport_bench ./build/cxxproc_test_child 21
```

The C++ benchmark covers 16 B, 64 B, 256 B, 1 KiB, 4 KiB, 64 KiB, 1 MiB, and 16 MiB. The recorded Linux Release run used Clang 23.1.2 with `import std`, one warmup per scenario, and 21 samples per series. The [CSV](benchmark-transport-linux.csv) contains 92 series. Percentiles use nearest rank (`ceil(n * p)`), so p99 is the observed maximum.

- Spawn isolates process creation from closing stdin and reaping. Forced termination starts after the child signals readiness. Cancellation measures the time from `request_stop()` until the waiting thread joins, including any delay before that thread enters `wait()`.
- Raw round-trips, exact-size reads, and delimited reads use one persistent child per scenario. The buffered reader is tested with 4, 64, and 256 KiB. Every round-trip checks the returned bytes and excludes spawn, warmup, and shutdown. Delimited throughput includes the two delimiter bytes in both directions.
- One-way transfer counts received bytes in the child. Bidirectional transfer sends and drains concurrently and validates every returned byte. Both run from after spawn to the child's final response. Small messages are repeated until at least 256 KiB of input is sent per sample. Bidirectional timing includes writer-thread creation and join, and byte validation.
- Native pipelines measure two or four stages with creation, transfer, capture, and reaping. Throughput counts payload bytes once. E8 measures post-spawn scaling separately for 1, 8, and 32 children.
- Parent CPU time uses the delta during the timed region. Child CPU and peak RSS cover its lifetime when available. Parent RSS is the peak up to the end of the series. Linux child RSS can reflect resident pages inherited before exec. These peaks describe the observed processes.

| Scenario | Median | p95 | p99 |
|---|---:|---:|---:|
| Spawn | 203.080 µs | 236.401 µs | 277.821 µs |
| Close stdin and reap | 945.152 µs | 1,095.923 µs | 1,172.362 µs |
| Force termination and reap | 134.670 µs | 179.491 µs | 209.241 µs |
| Cancel wait and join | 23.600 µs | 36.290 µs | 53.190 µs |
| 16 B round-trip | 12.560 µs | 13.360 µs | 17.460 µs |
| 16 MiB one-way transfer | 5.423 ms | 5.879 ms | 6.511 ms |
| 16 MiB bidirectional transfer | 25.340 ms | 25.939 ms | 27.113 ms |
| Four-stage pipeline, 16 MiB | 20.825 ms | 22.619 ms | 23.200 ms |

These figures are observations from the test environment. E0, the iostream benchmark, and the E8 scaling comparison can be reproduced with their original executables. In Native Lab, one sample per series exercised all 92 scenarios with headers, with ASan/UBSan, and with MinGW-w64/Wine. The same source tree passed 13 Linux header targets, 14 sanitizer targets, and five Wine targets. ConPTY was skipped under Wine as described in E9.

## Implementation audit

| Area | Evidence |
|---|---|
| E0 baseline | The benchmark and tests ran before the API changes. The historical CSVs are retained. |
| E1 interoperability | `process_integration` releases and adopts endpoints. `posix_edge_cases` writes through a borrowed descriptor and verifies flags and cleanup after rejected adoption. The Windows handle case uses Win32 APIs. |
| E2 framing and persistence | `buffered_integration` exercises fragmented multibyte delimiters, bounds, incomplete EOF, NUL, and preservation after timeout. A persistent fixture handles 4,096 variable-size requests, writes two replies per request in a single batch, and exits with status 41 after a partial response. |
| E3–E4 lifecycle | `process_integration` checks Linux signals, voluntary EOF, saturated output pipes, a child that ignores SIGTERM, timeout with ownership retained, and opt-in group teardown. Descendants holding pipes exercise leader exit, destruction, shutdown, and bounded draining. |
| E5 lookup | `which` cases cover replaced, empty, and unset PATH, working directories, disabled search, inaccessible or missing candidates, and the Windows suffix. |
| E6 pipelines | `pipeline_integration` checks byte preservation through three stages, slow consumers, per-stage stderr, early consumer exit, pipefail, stop, and a global deadline. It repeats 24 partial launch failures and checks descriptors or handles. Linux also verifies child reaping. |
| E7 additional channels | `posix_edge_cases` verifies cyclic mappings with socketpair. `posix_loopback_channel` uses TCP in Native Lab. `process_integration` verifies selective handle inheritance and variable collisions on Windows. |
| E8 reactor | `async_integration` covers pipe operations, pidfd exit, cancellation, absolute deadlines, teardown with pending operations, and idle CPU. The benchmark compares epoll and separate pumps with 1, 8, and 32 children. |
| E9 terminal | `pty_integration` covers controlling-terminal behavior, resize, raw mode, terminal-generated SIGINT, and EOF on Linux. The Windows implementation cross-compiles with MinGW-w64. |
| E10 resource metrics | `process_integration` verifies opt-in collection, sample retention, leader metrics, and separate Job Object accounting. |
| Integrations, benchmarks, and examples | All five external tests run independently of the core test suite. The CSVs contain recorded measurements. The capture and interactive examples built and ran on Linux. |

The final audit extended the buffered reader deadline over delimiter preparation and search while preserving bytes obtained before timeout. A zero timeout allows use of buffered bytes and one immediate native read attempt. The pipeline prioritizes timeout and I/O errors over incomplete draining or cancellation induced by another stage. On Windows, emergency pump cleanup avoids waiting indefinitely when force termination fails.

### Final validation matrix

| Configuration | CTest |
|---|---|
| Linux Release with modules and `import std` | 13 passed. TCP loopback was skipped due to local sandbox restrictions. |
| Native Lab Linux with `import std`, ASan, and UBSan | 14 passed, including TCP loopback and all five external integrations. |
| Native Lab Linux with the header fallback | 13 passed, including TCP loopback and all five external integrations. |
| Linux core with headers and all optional adapters disabled | 2 passed. TCP loopback was skipped due to local sandbox restrictions. |
| Native Lab Clang and MinGW-w64 with Wine | 5 passed. ConPTY was skipped due to the attachment failure described in E9. |

The prototype builds the core independently of the optional modules and uses C++23 throughout. The experimental reactor is Linux-only. Executor, coroutine, Asio, and IOCP integration remain design options. Windows evidence covers MinGW-w64 and Wine. Native Windows and MSVC runs remain pending, and GNU ld emitted the RTTI warnings recorded in the [historical validation](validation.md#mingw-and-wine).
