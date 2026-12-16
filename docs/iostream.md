# Optional iostream adapters

`cxxproc.iostream` wraps the byte endpoints from `cxxproc` for use with `std::getline`, formatted insertions and extractions, and block reads and writes. Formatting and buffering belong to the adapters. `communicate()` continues to use the byte endpoints directly.

## Usage

```cpp
#include <chrono>
#include <iostream>
#include <stdexcept>
#include <string>
import cxxproc.iostream;

using namespace std::chrono_literals;

auto child = cxxproc::spawn({
    .program = "/absolute/path/to/line_server",
    .err = cxxproc::redirect::inherit()
});
if (!child) throw std::runtime_error(child.error().message());

cxxproc::pipe_ostream input{
    child->take_stdin(), {.buffer_size = 8192, .io_timeout = 2s}
};
cxxproc::pipe_istream output{
    child->take_stdout(), {.buffer_size = 8192, .io_timeout = 2s}
};

input << "request\n" << std::flush;
std::string reply;
std::getline(output, reply);
if (!input || !output) {
    // last_error() reports the most recent native error, if any.
}

auto finished = input.finish(); // Send any pending bytes and close stdin.
if (!finished) throw std::runtime_error(finished.error().message());
auto status = child->wait(2s);
```

This pattern suits a child that reads one request, flushes its response, and returns to reading. For large independent inputs and outputs, `communicate()` keeps all three channels moving. With separate streams, the caller must read every active output channel to avoid a deadlock, for example when the child fills stderr before it writes a stdout reply.

## Ownership and concurrency

`take_stdin()`, `take_stdout()`, and `take_stderr()` transfer ownership. A later `communicate()` services only the endpoints still owned by the process. The adapter closes its own endpoint, and the process object still owns the child lifecycle.

The wrappers are non-copyable and non-movable, which keeps the stream buffer pointers and their associated streams stable. Separate input and output streams can be used on separate threads. Concurrent access to the same stream or buffer requires external synchronization. See [iostreams.threadsafety](https://eel.is/c++draft/iostreams.threadsafety).

## Buffering and data path

| Operation | Prototype behavior |
|---|---|
| Default input | 8 KiB buffer with read-ahead. |
| `peek()` | Returns a buffered byte without consuming it. |
| Large `read()` | Consumes buffered bytes first, then reads into the destination buffer when possible. |
| `unget()` | Preserves at least one byte of putback across refills and direct reads. |
| `readsome()` | Consumes buffered bytes only. It can return zero while the native pipe contains data. |
| Default output | Unbuffered. `xsputn()` writes blocks and handles partial writes. |
| Output with `buffer_size > 0` | Batches small writes and sends large blocks directly when the buffer is empty. |
| `flush()` | Sends pending bytes and leaves stdin open. |
| `finish()` / `close()` | Attempts to send pending bytes and closes the endpoint, including after an error. |

Unbuffered output sends small protocol messages immediately. When using a buffer to batch formatted insertions, call `flush()` at each message boundary and `finish()` when input is complete. The [adapter benchmark](iostream-benchmark.md) compares the two modes.

The adapters use `char` and preserve all byte values, including NUL, with their original encoding and line endings. Formatted operations use the stream's regular locale. Each adapter allocates its configurable buffer at construction.

The block transfer paths use the standard stream buffer extension points. See [streambuf.virt.get](https://eel.is/c++draft/streambuf.virt.get), [streambuf.virt.put](https://eel.is/c++draft/streambuf.virt.put), and [streambuf.pub.get](https://eel.is/c++draft/streambuf.pub.get).

## EOF, errors, timeouts, and cancellation

A native read that returns zero signals EOF. On a native error, the stream buffer stores the error in `last_error()` and throws `std::system_error`. Stream operations apply the usual `badbit` and exception-mask rules. Inspect the stream state or enable `exceptions(std::ios::badbit)` to receive an exception. When `sync()` fails it returns -1, causing `flush()` to set `badbit` and leaving the native error available through `last_error()`. See [istream.unformatted](https://eel.is/c++draft/istream.unformatted) and [ostream.unformatted](https://eel.is/c++draft/ostream.unformatted).

Each native read or write receives `io_timeout` and `stop`. The timeout starts over per `read_some()` or `write_some()`. As long as the producer keeps supplying bytes, a single formatted extraction or `getline()` can take longer than one I/O timeout. Use `communicate()` for a deadline covering an entire finite exchange.

`last_error()` retains the most recent native failure across `clear()`. Check the `result<void>` returned by `finish()` and `close()` directly. These operations preserve the stream's state bits and exception mask. If it is already in a failed state, they return the previous native error or a generic `io_error`. After `clear()` restores a good state, the historical error alone does not cause finalization to fail. `pipe_istream::close()` discards unread bytes that were prefetched into its buffer.

## Destruction and limits

The output adapter destructor closes the endpoint and discards any pending buffered bytes. Call `finish()` explicitly to send those bytes and report failure. See [ostream.cons](https://eel.is/c++draft/ostream.cons) and [streambuf.cons](https://eel.is/c++draft/streambuf.cons).

These are blocking, sequential byte streams. Seeking, wide characters, encoding detection, terminal behavior, and event-loop integration are outside the adapter's scope. The caller services all output channels for persistent processes. For finite exchanges, `communicate()` can service the owned channels together.

## Validation

The eight scenarios in [iostream_tests.cpp](../tests/iostream_tests.cpp) passed in the local GCC 14.2 Release build. They cover formatting and line reads across refills, `peek()` and `unget()`, request/response with `flush()`, concurrent binary transfer exceeding 1 MiB, EOF and native errors, exception masks, timeout, cancellation, broken pipes, and destructor behavior. Writing after close is tested with buffering enabled, where `sputc()` can otherwise accept a byte without a virtual call.
