# Linux backend design and limits

## Implementation

The backend requires Linux and glibc 2.34 or later. The implementation unit keeps `pid_t`, file descriptors, `pollfd`, and `posix_spawn` structures private to the module.

The backend creates pipes with `pipe2(O_CLOEXEC)` and sets `O_NONBLOCK` on the parent's end only. The child's standard descriptors remain blocking. The backend moves internal descriptors to 3 or higher, including when the caller starts with a standard descriptor closed. The spawn actions duplicate the configured sources onto descriptors 0, 1, and 2, then call `posix_spawn_file_actions_addclosefrom_np(3)` to close extra descriptors. Explicit additional channels follow the [channel mapping contract](evolution.md#e7--additional-channels).

`posix_spawn` receives separate arguments, an in-memory environment, and a working directory action. Executable scripts with a shebang follow the kernel's usual rules. A file with an unrecognized format fails to launch.

## Paths and environment

- `command.args` starts after `argv[0]`. The library fills `argv[0]` from `program`.
- A relative `cwd` is resolved against the parent's working directory at the time of the call. Relative program and redirection paths use the child's effective working directory.
- Bare names are looked up in the child's effective `PATH`. An unset `PATH` causes lookup to fail. An empty `PATH` or an empty entry means the child's working directory.
- With `search_path=false`, a bare name is treated as a relative path.
- The library checks the filesystem before `posix_spawn`. Another process can replace the executable between lookup and spawn.
- The library leaves the parent's environment, working directory, and process-wide signal dispositions alone. Synchronize calls that snapshot this state with application calls to `setenv`, `putenv`, `unsetenv`, or `chdir`.

## I/O pump

`communicate()` multiplexes stdin, stdout, and stderr on the calling thread. `poll` also watches a descriptor from `pidfd_open` when available and an `eventfd` signaled through the stop token. If `pidfd_open` is unavailable, the backend checks `waitpid` at intervals of at most 20 ms while the child is active.

Each pass reads a limited number of chunks per stream so the pump can service the other channel and check the deadline even under continuous output. It reuses its transfer buffer. Capture and callbacks are independent. By default, reaching the capture limit discards excess bytes while draining continues.

After `POLLHUP`, reads continue until `read` returns zero. Partial writes advance the input cursor. `EINTR` returns control to the loop with the original deadline. `EPIPE` closes stdin and sets `stdin_closed_early` while output continues draining.

To handle `SIGPIPE`, the backend masks it on the writing thread, preserves any already pending signal, consumes a newly pending signal when a write returns `EPIPE`, and restores the thread's mask. These extra system calls keep the application's process-wide signal disposition intact. The output capture path needs only the read side.

## Ownership, deadlines, and failures

By default, a process object owns the direct child. Destruction and move assignment terminate and reap any child still owned by the object. Applications must leave reaping to the library, including when they install a generic `waitpid(-1, ...)` handler. See [process groups](evolution.md#e4--process-groups-and-descendants) for opt-in descendant management.

The `communicate()` deadline starts on entry, after process creation. Cancellation, the terminate-on-overflow policy, and deadline expiry terminate and reap the child, drain a limited amount of available output, and close remaining endpoints. The result preserves the bytes and counters already collected. Callback runtime, OS scheduling, and a child blocked in an uninterruptible kernel operation can extend the elapsed time.

Following normal exit, a descendant can still hold an inherited pipe open. `post_exit_drain_timeout` defaults to 250 ms and reports `drain_timeout` with `output_incomplete` when the drain deadline expires.

`wait()` waits for exit without draining pipes. A wait timeout leaves the child owned by the process object. Manual reads and writes support per-operation timeouts and cancellation. Drain active output pipes while waiting if the child can fill them.

## Primary references

Consulted on December 13, 2026.

- [posix_spawn(3)](https://man7.org/linux/man-pages/man3/posix_spawn.3.html)
- [pipe(2)](https://man7.org/linux/man-pages/man2/pipe.2.html)
- [pipe(7)](https://man7.org/linux/man-pages/man7/pipe.7.html)
- [poll(2)](https://man7.org/linux/man-pages/man2/poll.2.html)
- [pidfd_open(2)](https://man7.org/linux/man-pages/man2/pidfd_open.2.html)
- [pidfd_send_signal(2)](https://man7.org/linux/man-pages/man2/pidfd_send_signal.2.html)
- [eventfd(2)](https://man7.org/linux/man-pages/man2/eventfd.2.html)
- [pthread_sigmask(3)](https://man7.org/linux/man-pages/man3/pthread_sigmask.3.html)
- [sigtimedwait(2)](https://man7.org/linux/man-pages/man2/sigtimedwait.2.html)
- [close(2)](https://man7.org/linux/man-pages/man2/close.2.html)
- [wait(2)](https://man7.org/linux/man-pages/man2/waitpid.2.html)
- [exec(3)](https://man7.org/linux/man-pages/man3/exec.3.html)
- [glibc commit adding addclosefrom_np](https://sourceware.org/pipermail/glibc-cvs/2021q3/073654.html)
