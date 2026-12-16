# Windows backend design

This note describes the prototype's native Windows backend. Native execution is needed to validate handle inheritance, cancellation, and pipe EOF. See the [validation matrix](validation.md) for results from cross-compilation and Wine.

## Pipes and concurrent I/O

`CreatePipe` creates anonymous pipes with synchronous I/O. Servicing all three standard streams with blocking calls would require separate reader and writer threads. The prototype uses local byte-mode named pipes with unique internal names.

- The parent opens its endpoints with `FILE_FLAG_OVERLAPPED`. The child receives synchronous endpoints.
- `PIPE_TYPE_BYTE` delivers a byte stream. Line and message boundaries belong to the caller's protocol.
- The backend combines `PIPE_WAIT` with overlapped I/O. `PIPE_NOWAIT` is a legacy nonblocking mode.
- The parent waits on separate events for stdin, stdout, and stderr along with the process handle. The set fits in `WaitForMultipleObjects`.

`communicate()` keeps at most one outstanding operation per channel and reuses its buffers. The calling thread services all channels and runs callbacks before the call returns.

Official references

- [Anonymous Pipe Operations](https://learn.microsoft.com/en-us/windows/win32/ipc/anonymous-pipe-operations)
- [Synchronous and Overlapped Pipe I/O](https://learn.microsoft.com/en-us/windows/win32/ipc/synchronous-and-overlapped-input-and-output)
- [CreateNamedPipeW](https://learn.microsoft.com/en-us/windows/win32/api/namedpipeapi/nf-namedpipeapi-createnamedpipew)
- [ConnectNamedPipe](https://learn.microsoft.com/en-us/windows/win32/api/namedpipeapi/nf-namedpipeapi-connectnamedpipe)
- [WaitForMultipleObjects](https://learn.microsoft.com/en-us/windows/win32/api/synchapi/nf-synchapi-waitformultipleobjects)

## Cancellation and lifetime

`CancelIoEx` requests cancellation. Buffers and `OVERLAPPED` structures must remain valid until the operation completes. On each exit path, the backend cancels outstanding operations and collects their results with `GetOverlappedResult` before freeing memory or closing events. An operation can still complete normally while cancellation is being requested.

After a timeout, cancellation, or terminate-on-overflow, the backend terminates and waits for the child, collects up to 16 rounds of ready output, and closes the channels. The normal post-exit drain allowance is bypassed on these paths. The kernel still controls completion of cancellation and termination, so the elapsed time can exceed the configured timeout.

Process exit and pipe EOF are separate events. A descendant can retain a write handle after the direct child exits. The post-exit drain deadline bounds that wait and reports incomplete output.

Official references

- [CancelIoEx](https://learn.microsoft.com/en-us/windows/win32/api/ioapiset/nf-ioapiset-cancelioex)
- [Canceling Pending I/O Operations](https://learn.microsoft.com/en-us/windows/win32/fileio/canceling-pending-i-o-operations)
- [GetOverlappedResult](https://learn.microsoft.com/en-us/windows/win32/api/ioapiset/nf-ioapiset-getoverlappedresult)
- [ReadFile](https://learn.microsoft.com/en-us/windows/win32/api/fileapi/nf-fileapi-readfile)
- [WriteFile](https://learn.microsoft.com/en-us/windows/win32/api/fileapi/nf-fileapi-writefile)

## Handle inheritance and environment

`STARTUPINFOEXW` with `PROC_THREAD_ATTRIBUTE_HANDLE_LIST` limits the handles inherited by the child. Listed handles must be inheritable, and the call to `CreateProcessW` uses `bInheritHandles=TRUE`. The parent closes its copies of the child's endpoints after process creation so that EOF and broken-pipe conditions are observable.

When inheritance is enabled, the backend copies `GetEnvironmentStringsW` into a separate environment block. It applies updates case-insensitively, preserves internal entries such as `=C:`, sorts the entries, and ends the block with two NUL characters. `CREATE_UNICODE_ENVIRONMENT` identifies the UTF-16 block. The parent's environment is left intact.

Official references

- [UpdateProcThreadAttribute](https://learn.microsoft.com/en-us/windows/win32/api/processthreadsapi/nf-processthreadsapi-updateprocthreadattribute)
- [CreateProcessW](https://learn.microsoft.com/en-us/windows/win32/api/processthreadsapi/nf-processthreadsapi-createprocessw)
- [Environment Variables](https://learn.microsoft.com/en-us/windows/win32/procthread/environment-variables)
- [CompareStringOrdinal](https://learn.microsoft.com/en-us/windows/win32/api/stringapiset/nf-stringapiset-comparestringordinal)

## Arguments, names, and limits

`CreateProcessW` takes a mutable command line. The backend serializes the C++ argument vector using Microsoft's CRT rules for empty arguments, spaces, quotes, and backslashes preceding a quote or closing delimiter. Programs with their own parsers may use different conventions. To launch `.cmd` or `.bat` scripts, specify an interpreter explicitly.

The backend creates local, single-instance named pipes with names generated by `BCryptGenRandom` and a DACL granting access to the effective user's SID. The default named-pipe descriptor would grant read access to Everyone and anonymous users. Another process running as the same user is inside the same access boundary.

Executable lookup uses the child's effective `PATH`. Empty and relative entries are resolved against the child's working directory, and bare names without an extension receive `.exe`. An unset `PATH` yields a file-not-found error for bare-name lookup. The lookup is independent of `PATHEXT` and any separate search in the parent's environment. Use an absolute or ordinary relative path. Drive-relative paths such as `C:tool` depend on per-drive state and are rejected. Relative redirection paths use the child's working directory.

For `inherit()`, the backend duplicates the parent's standard handle and passes the copy to the child. If the parent's handle is missing, the child receives `NUL`. Termination applies to the direct child by default. See [Job Objects](evolution.md#e4--process-groups-and-descendants) for opt-in descendant management.

`FlushFileBuffers` on the server end of a named pipe can wait for the client to consume the bytes. The iostream adapter's `flush()` only transfers bytes from its own buffer to the backend.

Windows exit codes are unsigned 32-bit values. The backend checks whether the process handle is signaled because 259, also used by `STILL_ACTIVE`, is a valid final exit code.

Normal teardown uses `CloseHandle` without reusing the instance. `DisconnectNamedPipe` would discard pending bytes the client has yet to read. Native Windows validation still needs to exercise a final stdin write followed by close, including when the child starts reading late.

Official references

- [Parsing C Command-Line Arguments](https://learn.microsoft.com/en-us/cpp/c-language/parsing-c-command-line-arguments?view=msvc-170)
- [Named Pipe Security and Access Rights](https://learn.microsoft.com/en-us/windows/win32/ipc/named-pipe-security-and-access-rights)
- [FlushFileBuffers](https://learn.microsoft.com/en-us/windows/win32/api/fileapi/nf-fileapi-flushfilebuffers)
- [Terminating a Process](https://learn.microsoft.com/en-us/windows/win32/procthread/terminating-a-process)
- [DisconnectNamedPipe](https://learn.microsoft.com/en-us/windows/win32/api/namedpipeapi/nf-namedpipeapi-disconnectnamedpipe)
