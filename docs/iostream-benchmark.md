# iostream adapter benchmark

This local Release run used GCC 14.2 on x86-64 Linux on December 13, 2026. Raw results are in [iostream-benchmark.csv](iostream-benchmark.csv).

```sh
cmake --build build --target cxxproc_iostream_bench
./build/cxxproc_iostream_bench ./build/cxxproc_test_child
```

Each scenario ran one warmup and five timed samples. Timing covers process creation, writing, closing stdin, reading the child's byte count, and waiting for exit. The helper's `count` mode reports the bytes received. Every sample checks the count and exit status. Payload preparation is outside the timed region. Adapter and buffer allocation are inside it.

| Scenario | Bytes | Median | Min–max |
|---|---:|---:|---:|
| `pipe_writer.write_all`, large block | 16,777,216 | 11.990 ms | 7.200–18.891 ms |
| `ostream.write`, no buffer | 16,777,216 | 19.127 ms | 7.103–46.600 ms |
| `ostream.write`, 8,192-byte buffer | 16,777,216 | 8.870 ms | 7.149–9.259 ms |
| `pipe_writer.write_all`, preformatted records | 105,386 | 1.581 ms | 1.415–4.903 ms |
| Repeated `operator<<`, no buffer | 105,386 | 20.460 ms | 18.986–21.714 ms |
| Repeated `operator<<`, 8,192-byte buffer | 105,386 | 1.605 ms | 1.522–2.033 ms |

Batching small writes reduced median time by a factor of about 12.7. Both formatted cases format the same 4,096 records within the timed region. The preformatted case provides a transport reference with formatting cost excluded.

The spread in the large-block samples is wide enough to obscure small differences. The run used a shared machine with no CPU affinity, workload isolation, or frequency control. `xsputn()` can write large blocks directly when the adapter buffer is empty, and the optional buffer batches small writes. Request/response latency would require a benchmark that flushes each request and waits for its reply.
