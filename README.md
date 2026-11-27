# Where Do the Nanoseconds Go?

Per-stage latency analysis of a NASDAQ ITCH 5.0 market-data pipeline:

~~~text
ITCH file → UDP replay → receive thread → SPSC queue → order book
~~~

The project focuses on a simple question:

> Where does the time go between sending a market-data message and updating the order book?

Instead of reporting one average, the pipeline records latency at several boundaries, validates the resulting order book, investigates tail-latency outliers, and compares receive strategies and compiler optimizations.

## Highlights

- Processes real NASDAQ ITCH 5.0 data.
- Reconstructs an order book from Add, Execute, Cancel, Delete, and Replace messages.
- Uses a cache-line-aligned lock-free SPSC queue between receive and parse threads.
- Detects UDP packet loss with a gap-free 64-bit sequence number.
- Records per-stage latency using RDTSCP.
- Logs trace records through a separate SPSC queue and logger thread.
- Attributes scheduler-induced latency using Linux ftrace.
- Supports blocking recv, batched recvmmsg, and user-space busy polling.
- Includes offline order-book, handler-level, and PGO benchmarks, plus a documented linker-layout experiment.
- Validated over a full trading day containing 268.7 million ITCH messages.

## Architecture

~~~mermaid
flowchart LR
    A[NASDAQ ITCH file] --> B[UDP replayer]
    B -->|Sequence + optional sender TSC + ITCH message| C[Linux UDP socket]
    C --> D[Receive thread]
    D --> E[Lock-free SPSC queue]
    E --> F[Parse thread]
    F --> G[Order book]
    D --> H[Receive timestamp]
    F --> I[Dequeue and book timestamps]
    H --> J[Trace SPSC queue]
    I --> J
    J --> K[Logger thread]
    K --> L[Binary trace]
    L --> M[Python percentile analyser]
~~~

### Thread assignment used in the experiments

~~~text
Replayer thread : dedicated CPU
Receive thread  : dedicated CPU
Parse thread    : dedicated CPU
Logger thread   : dedicated CPU
~~~

CPU affinity restricts where a thread may run. It does not prevent other processes from running on the same CPU. The scheduler investigation in this project demonstrates why that distinction matters.

## Packet format

The replayer sends one ITCH message per UDP datagram. The sequence number is stored in host byte order; the ITCH length remains big-endian, as in the source file.

Legacy packet:

~~~text
+------------------+------------------+--------------------+
| Sequence number  | ITCH length      | ITCH message       |
| uint64, host     | uint16, big-end  | length bytes       |
+------------------+------------------+--------------------+
~~~

Timestamped packet:

~~~text
+------------------+------------------+------------------+--------------------+
| Sequence number  | Sender TSC       | ITCH length      | ITCH message       |
| uint64, host     | uint64, host     | uint16, big-end  | length bytes       |
+------------------+------------------+------------------+--------------------+
~~~

The sequence number makes UDP loss visible. Sender timestamps are optional; rev3 enables them with the receiver flag --sender-tsc, and the replayer adds them with --timestamp. Legacy packets remain available by omitting both flags.

## Measurement boundaries

The flight recorder records timestamps at several points:

~~~text
T_send   : immediately before each sender send attempt
T_rx     : immediately after recv/recvmmsg/nonblocking recv succeeds
T_deq    : after the parser removes the message from the SPSC queue
T_book   : after the order-book update completes
~~~

The analyser reports:

~~~text
send → receive return
receive return → dequeue
dequeue → book
receive return → book
send → book
~~~

Packets returned together by recvmmsg share the timestamp taken when that receive call returns. The sender timestamp is refreshed on every retry, so a received packet carries the successful send attempt's timestamp.

These are application and loopback measurements. Send-to-receive-return is not kernel-only latency; it includes the sender syscall, local kernel/network path, and receiver wake-up or polling. The measurements are not:

- NIC-to-book latency
- Physical wire-to-book latency
- Exchange-to-trade latency
- Tick-to-trade latency

The sender and receiver execute on the same machine and use its invariant-TSC domain. Sender-TSC experiments check for negative cross-core deltas before interpreting those measurements.

## Correctness validation

Correctness is checked before performance results are accepted.

### Full-day replay

A complete trading day produced:

~~~text
Input messages       : 268,744,780
Book updates         : 263,241,937
Peak live orders     : 1,924,078
Missing references   : 0
Over-executions      : 0
Duplicate references : 0
Live orders at close : 0
~~~

The empty end-of-day book provides a useful whole-day invariant: every live order added during the session was eventually executed, cancelled, deleted, or replaced.

### Additional checks

- Python reference decoder versus C++ message counts.
- Sent equals received plus lost.
- Parsed equals received.
- Zero malformed datagrams.
- Zero trace-record drops.
- Offline and UDP order-book counters match for the same message range.
- Deterministic final-state fingerprint across compiler and linker variants.

## Quiet-core latency baseline

The first measurements showed a large difference between typical and tail latency:

~~~text
p50      : hundreds of nanoseconds
p99.9    : several milliseconds
~~~

Linux scheduler tracing found that unrelated processes were preempting the pinned parser thread.

In one experiment:

~~~text
Application latency spike : approximately 17.295 ms
Parser off-CPU gap        : approximately 17.292 ms
Queue accumulation        : approximately 17 ms of incoming traffic
~~~

The three independent measurements identified the same scheduler event.

After moving unrelated workloads away from the benchmark CPUs, the 100K messages/s baseline became:

| Stage | p50 | p99 | p99.9 | Maximum |
|---|---:|---:|---:|---:|
| Receive return → dequeue | 160 ns | 200 ns | 1.49 µs | 1.07 ms |
| Dequeue → book | 60 ns | 561 ns | 1.11 µs | 426 µs |
| Receive return → book | **220 ns** | **751 ns** | **1.94 µs** | 1.07 ms |

The main lesson was:

> CPU affinity is not CPU isolation.

Removing scheduler interference barely changed median latency, but dramatically reduced the tail.

## Receive-path experiments

The receiver supports three modes:

~~~bash
--rx-mode recv
--rx-mode recvmmsg --batch 16
--rx-mode busy-poll
~~~

### Blocking recv

- Lowest CPU consumption.
- Appropriate default mode.
- Can experience scheduler and wake-up-driven tail latency.

### Batched recvmmsg

At 300K messages/s, one measured run had:

~~~text
Average datagrams per call : approximately 2.48
RX CPU reduction           : approximately 3.7%
~~~

The improvement was workload-dependent and did not remain consistent across all tested rates. recv therefore remains the default.

### User-space busy polling

Busy polling repeatedly executes nonblocking recv calls and uses pause when no packet is available. The following sender-TSC experiment used five million messages per run, four repetitions per mode/rate, and alternating mode order. CPU assignment was replayer 9, RX 6, parser 7, logger 8. Both modes used the same -O2 -D_GNU_SOURCE binaries, 32 MiB receive-buffer setting, book, and ITCHTRC2 timestamp path.

Each table entry below is the median across four runs of the per-run p99.9. The analyser skips the first 5% of trace records in each run.

| Rate | RX mode | Send → receive-return p99.9 | Receive-return → book p99.9 | Send → book p99.9 | RX CPU (ns/message) |
|---:|:---|---:|---:|---:|---:|
| 100K/s | recv | 4.30 ms | 4.07 ms | 6.84 ms | 3,111 |
| 100K/s | busy-poll | 3.64 ms | 2.45 ms | 4.99 ms | 9,994 |
| 300K/s | recv | 5.07 ms | 2.94 ms | 7.11 ms | 1,380 |
| 300K/s | busy-poll | 205 µs | 12.0 µs | 409 µs | 3,323 |

At 300K messages/s, busy polling reduced send-to-book p99.9 by approximately **17×**, while consuming approximately **2.4×** the RX CPU time. At 100K/s the p99.9 medians were closer, and the four-run ranges overlapped.

Busy polling intentionally consumes CPU while waiting:

| Rate | RX mode | Empty polls per run (median) | Involuntary context switches per run (median) | Achieved sender rate | Loss |
|---:|:---|---:|---:|---:|---:|
| 100K/s | recv | 0 | 369 | 100,000 msg/s | 0 |
| 100K/s | busy-poll | 268.3M | 621 | 100,000 msg/s | 0 |
| 300K/s | recv | 0 | 619 | 300,030 msg/s | 0 |
| 300K/s | busy-poll | 69.8M | 2,066 | 300,030 msg/s | 0 |

The full median latency distributions (p50 / p99 / p99.9, ns) are:

| Rate | RX mode | Send → receive return | Receive return → book | Send → book |
|---:|:---|---:|---:|---:|
| 100K/s | recv | 9,178 / 510,813 / 4,295,285 | 230 / 2,143 / 4,073,904 | 9,448 / 804,620 / 6,841,974 |
| 100K/s | busy-poll | 2,318 / 127,362 / 3,640,193 | 180 / 1,242 / 2,447,266 | 2,534 / 507,063 / 4,992,644 |
| 300K/s | recv | 4,576 / 758,541 / 5,069,812 | 190 / 1,097 / 2,944,508 | 4,792 / 1,096,324 / 7,112,577 |
| 300K/s | busy-poll | 2,253 / 2,984 / 205,440 | 180 / 741 / 12,012 | 2,453 / 3,931 / 408,541 |

The p99.9 run-to-run ranges (minimum–maximum of the four per-run p99.9 values) show substantial tail variability, especially at 100K/s:

| Rate | RX mode | Send → receive return | Receive return → book | Send → book |
|---:|:---|---:|---:|---:|
| 100K/s | recv | 2.52–13.98 ms | 3.36–5.97 ms | 4.93–19.20 ms |
| 100K/s | busy-poll | 1.10–6.16 ms | 0.79–5.46 ms | 1.86–8.10 ms |
| 300K/s | recv | 4.31–5.73 ms | 2.64–4.33 ms | 5.76–8.47 ms |
| 300K/s | busy-poll | 45–566 µs | 6.8–17.9 µs | 224–576 µs |

All 16 runs used sender timestamps and ITCHTRC2 traces. Every run had zero negative send-to-receive and send-to-book TSC deltas, packet loss, reordering, malformed packets, queue-full events, and trace drops; book counters matched across runs.

These measurements use the 128-byte ITCHTRC2 SPSC slot, versus 64 bytes in the historical baseline. Do not compare the new receive-to-book values directly with historical 64-byte-slot busy-poll results.

## Sender syscall batching

At maximum replay throughput, the single-datagram sender consumed approximately one CPU core, predominantly in kernel time. Replacing one blocking `send()` per datagram with blocking `sendmmsg()` batches of eight reduced successful send calls from 5M to 625K per run. Across six alternating 5M-message pairs, batching increased median throughput from 480.6K to 535.9K msg/s (+11.3%) and reduced system CPU per message from 1,998 to 1,838 ns (−7.4%). All runs completed with zero packet loss, partial sends, retries, or trace drops.

The 8× reduction in send calls produced a much smaller reduction in system CPU, indicating that substantial per-datagram kernel work remains. Without kernel sampling, this experiment attributes the gain to batching the send path but does not isolate individual kernel functions.

For an unpaced batch-8 replay, start the receiver without `--sender-tsc` and run:

~~~bash
./build/itch_replay itch/test1.itch 127.0.0.1 9999 \
    --count 5000000 --cpu 9 --send-batch 8
~~~

A follow-up maximum-throughput sweep ran three unpaced 5M-message trials at each batch size, with sender timestamps disabled consistently and trace sampling set to 1/64. The CPU mapping remained replay 9, RX 6, parser 7, logger 8.

| Send batch | Median throughput | Sender system CPU/message | RX CPU/message | Parse-thread CPU | Successful send calls | Sampled max SPSC depth (median; range) |
|---:|---:|---:|---:|---:|---:|---:|
| 1 | 477.6K msg/s | 2,032 ns | 1,179 ns | 99.9% | 5,000,000 | 3,183; 357–4,525 |
| 8 | 534.0K msg/s | 1,860 ns | 1,097 ns | 99.9% | 625,000 | 368; 245–11,049 |
| 16 | 542.3K msg/s | 1,822 ns | 1,082 ns | 99.9% | 312,500 | 255; 152–5,633 |
| 32 | 547.9K msg/s | 1,808 ns | 1,062 ns | 99.9% | 156,250 | 42; 24–6,265 |

All 12 runs received and parsed all 5M messages, with zero loss, queue-full events, partial sends, retries, or trace drops. Increasing the batch from 8 to 32 added about 2.6% throughput, with diminishing gains from 16 to 32. The parser thread is a busy-poll consumer, so its approximately 100% CPU figure indicates that it occupies a core; it does not mean that `OrderBook::apply()` alone uses that core. The sampled queue depths showed no evidence of sustained buildup, and the sender remained near one core of CPU. This sweep omitted sender timestamps, so its absolute CPU figures are a separate configuration from the timestamped paired comparison above.

### Trace-instrumentation check

To check whether live trace recording was limiting this load, six alternating 5M-message pairs compared batch-32 replay with trace sampling at 1/64 against a counters-only receiver (`--no-trace`). Sender timestamps were disabled in both configurations. Both used the same 128-byte SPSC slot, socket buffer, receive mode, CPU mapping, and sender binary.

| Receiver instrumentation | Median achieved rate | Parser CPU/message | Empty queue polls/message |
|---|---:|---:|---:|
| Trace sampled 1/64 | 537.9K msg/s | 1,857 ns | 67.9 |
| Counters only | 538.2K msg/s | 1,857 ns | 70.7 |

The median throughput difference was about 0.05%, below the 1.46% median absolute variation measured by the earlier A/A control. One counters-only run was notably slower, so these trials show no repeatable throughput gain from disabling trace recording at this sampling rate; they do not establish that tracing has zero cost. All 12 runs received and parsed all 5M packets, with zero loss, queue-full events, and trace drops in the traced runs. Queue-depth samples did not show sustained buildup. The parser made roughly 61–75 unsuccessful queue polls per message, consistent with the busy-poll loop spending much of its time checking an empty queue. The per-poll counters themselves add instrumentation overhead and are present in both configurations.

Reproduce the comparison with:

~~~bash
TRACE=1 SENDER_TSC=0 SEND_BATCH=32 MODE=rev3 RATE=0 COUNT=5000000 SAMPLE=64 \
  REPLAY_CPU=9 RX_CPU=6 PARSE_CPU=7 LOG_CPU=8 scripts/run_pipeline.sh
TRACE=0 SENDER_TSC=0 SEND_BATCH=32 MODE=rev3 RATE=0 COUNT=5000000 SAMPLE=64 \
  REPLAY_CPU=9 RX_CPU=6 PARSE_CPU=7 LOG_CPU=8 scripts/run_pipeline.sh
~~~

This comparison isolates the trace timestamps, trace-queue traffic, and logger from the counters-only path. It does not test a smaller SPSC slot; the 128-byte slot remains in both runs.

## SPSC queue

The receive and parse threads communicate through a bounded single-producer, single-consumer ring.

Important properties:

- Power-of-two capacity.
- Index wrap using a bit mask.
- Monotonic head and tail counters.
- Acquire/release memory ordering.
- Producer and consumer state on separate cache lines.
- Cached copies of the opposite index.
- No lock or compare-and-swap operation in the steady-state path.

Conceptually:

~~~text
Producer                              Consumer

write slot
tail.store(release)
                         ─────────►   tail.load(acquire)
                                     read slot
                         ◄─────────   head.store(release)
head.load(acquire)
reuse slot
~~~

Only one producer and one consumer may use the queue.

## Order-book representation

~~~text
Order lookup:
    std::unordered_map<order_reference, Order>

Books:
    array/vector indexed by stock-locate code

Bid price levels:
    std::map<price, shares, descending>

Ask price levels:
    std::map<price, shares, ascending>
~~~

Prices remain fixed-point integers. They are not converted to floating point inside the book.

Handled ITCH messages:

| Type | Meaning |
|---|---|
| A | Add order |
| F | Add order with attribution |
| E | Order executed |
| C | Order executed with price |
| X | Order cancel |
| D | Order delete |
| U | Order replace |

## Handler-level measurements

The offline benchmark reconstructs the starting order book and times OrderBook::apply() over real ITCH messages.

Minimum timestamp-pair overhead:

~~~text
32 cycles
~~~

Handler measurements:

| Handler | Count | p50 cycles | p99 cycles | p99.9 cycles |
|---|---:|---:|---:|---:|
| X, cancel | 33,074 | 416 | 3,520 | 5,408 |
| A, existing level | 968,736 | 448 | 2,272 | 3,616 |
| A, new level | 800,356 | 512 | 2,432 | 4,256 |
| F, attributed add | 646,380 | 512 | 2,944 | 4,256 |
| E, execute | 52,142 | 704 | 4,768 | 6,336 |
| C, execute with price | 1,894 | 960 | 4,352 | 5,280 |
| U, replace | 421,383 | 1,312 | 5,792 | 7,584 |
| D, level survives | 498,810 | 192 | 928 | 1,248 |
| D, level removed | 480,152 | 256 | 1,728 | 2,784 |

Key findings:

- Replace was the most expensive common operation.
- Deleting the final order at a price level had a wider tail than deleting an order while the level survived.
- Creating a new price level was only modestly more expensive than adding to an existing level.
- The measurements did not justify assuming that allocation alone was the dominant bottleneck.

## Offline benchmark

Compiler experiments use an offline benchmark:

~~~text
Preloaded ITCH messages
        ↓
Untimed prefix replay
        ↓
Timed OrderBook::apply() window
        ↓
Untimed correctness validation
~~~

The measured interval excludes:

- UDP
- Socket processing
- SPSC queue
- Logger thread
- File I/O
- Prefix reconstruction
- Fingerprint calculation

Allocation and data-structure operations performed by OrderBook::apply() remain included.

Example:

~~~bash
./build/bench_book itch/test1.itch --start 5000000 --count 5000000 --repeat 5 --cpu 4
~~~

## Compiler experiments

The project compared:

~~~text
-O2
-O3
-O3 -march=native
-O3 -march=native -flto
GCC profile-guided optimization
~~~

### O2 versus O3

For one 5M-message window:

~~~text
O2 median : approximately 58 ns/input message
O3 median : approximately 62 ns/input message
~~~

The difference was small enough that the project does not claim a meaningful O3 improvement.

### Profile-guided optimization

Training used the first 5M messages; evaluation used the following 5M messages.

Correctness matched exactly:

~~~text
Book updates    : 3,902,927
Live orders     : 1,629,240
Crossed updates : 115
Fingerprint     : 367cce8e9d2fd650
~~~

Performance:

~~~text
O2 median       : 181.804 ns/input message
O2 + PGO median : 193.578 ns/input message
~~~

PGO did not demonstrate an improvement on the held-out workload. This is retained as a negative result rather than hiding it.

## Linker-layout experiment

The benchmark was compiled once with -O2 -ffunction-sections. The same object file was linked twice with LLD: default layout and a reordered layout using --symbol-ordering-file.

The reordered layout placed:

~~~text
main → OrderBook::apply → OrderBook::add → OrderBook::level_change
~~~

Six alternating paired comparisons produced:

~~~text
Median paired time reduction : +0.59%
Range                        : -3.91% to +6.58%
Reordered faster             : 5 of 6 pairs
~~~

The result was not stable enough to claim a clear layout improvement.

## Building

Requirements:

- Linux
- GCC with C++20 support
- Python 3 with NumPy
- GNU Make
- Optional: LLD
- Optional: Linux tracing filesystem access

Build:

~~~bash
make
~~~

Build with custom optimization flags:

~~~bash
make clean
make OPT="-O2"

make clean
make OPT="-O3 -march=native"
~~~

Show available targets:

~~~bash
make help
~~~

The optional SPSC stress/ThreadSanitizer target is built when the spsc/spsc_test.cpp harness is present.

## Data setup

Market-data files are intentionally excluded from Git.

Download a NASDAQ ITCH 5.0 capture and decompress it:

~~~bash
zcat 12302019.NASDAQ_ITCH50.gz > itch/12302019.itch
~~~

Create a smaller working file if needed:

~~~bash
head -c 1000000000 itch/12302019.itch > itch/test1.itch
~~~

The benchmark requires the requested start plus count messages to exist in the file.

## Running the pipeline

The examples below use CPUs 6–9; choose CPUs allowed by your machine's affinity mask. The receiver and replayer must agree on whether sender timestamps are present.

### Blocking receive

~~~bash
./build/itch_rev3 9999 --rcvbuf 33554432 \
    --rx-cpu 6 --parse-cpu 7 --log-cpu 8 --mlock \
    --rx-mode recv --sender-tsc --expect 5000000 \
    --trace results/recv.bin
~~~

In another terminal:

~~~bash
./build/itch_replay itch/test1.itch 127.0.0.1 9999 \
    --count 5000000 --rate 100000 --cpu 9 --timestamp
~~~

### Batched receive

~~~bash
./build/itch_rev3 9999 --rcvbuf 33554432 \
    --rx-cpu 6 --parse-cpu 7 --log-cpu 8 --mlock \
    --rx-mode recvmmsg --batch 16 --sender-tsc \
    --expect 5000000 --trace results/recvmmsg.bin
~~~

### Busy poll

~~~bash
./build/itch_rev3 9999 --rcvbuf 33554432 \
    --rx-cpu 6 --parse-cpu 7 --log-cpu 8 --mlock \
    --rx-mode busy-poll --sender-tsc --expect 5000000 \
    --trace results/busy.bin
~~~

## Automated experiments

Examples:

~~~bash
make unit
make book
make lat
make max
make sweep
make loss
make bench-book
make pgo-build
make pgo-eval
~~~

Custom run:

~~~bash
make lat RATE=300000 COUNT=5000000 \
    REPLAY_CPU=9 RX_CPU=6 PARSE_CPU=7 LOG_CPU=8
~~~

Select the receive mode for the pipeline runner with RX_MODE=recv, RX_MODE=recvmmsg, or RX_MODE=busy-poll. Set RX_BATCH for recvmmsg.

Results are written under results/<timestamp>_<run-name>/. A run records:

- Source-data identity
- Message count and replay rate
- CPU assignments and receive-buffer size
- Compiler flags and Git revision
- Kernel, CPU model, and virtualization environment
- Receiver and replayer logs
- Trace analysis and correctness status

## Trace analysis

Analyse a binary trace:

~~~bash
python3 reciever/analyze.py results/trace.bin
~~~

The analyser reports:

- p50, p90, p99, p99.9, p99.99, maximum, and mean
- Latency by ITCH message type
- Queue-stall episodes
- Negative cross-core TSC deltas
- Sender-to-receiver and sender-to-book latency for version-2 traces

## Scheduler investigation

The repository includes a helper for scheduler tracing:

~~~bash
scripts/trace_cpu.sh 4 60 parse
~~~

The script uses Linux scheduler tracing to report:

- Tasks that ran on the selected CPU
- Time each task held the CPU
- Parse-thread off-CPU intervals
- The longest interruptions
- Which task ran during each interruption

This was used to correlate scheduler events with application latency spikes.

## Repository structure

~~~text
.
├── benchmark/
│   └── bench_book.cpp
├── itch/
│   ├── itch_count.cpp
│   ├── itch_peek.py
│   └── itch_replay.cpp
├── orderbook/
│   ├── itch_book.cpp
│   └── orderbook.hpp
├── reciever/
│   ├── analyze.py
│   ├── itch_rev.cpp
│   ├── itch_rev2.cpp
│   ├── itch_rev3.cpp
│   └── tsc.hpp
├── scripts/
│   ├── run_pipeline.sh
│   └── trace_cpu.sh
├── spsc/
│   └── spsc.hpp
├── Makefile
└── README.md
~~~

The directory is currently named reciever for compatibility with the existing repository layout.

## What did not clearly help

Several reasonable optimizations did not produce strong, repeatable gains:

- O3 did not clearly outperform O2.
- -march=native did not produce a substantial improvement.
- GCC PGO did not improve the held-out offline workload.
- LLD symbol ordering changed function placement but produced only a 0.59% median paired improvement with significant variability.
- recvmmsg produced only workload-dependent, modest CPU gains.

Negative results are retained because they help distinguish measured improvements from optimization folklore.

## What mattered

The largest improvements did not come from compiler flags. They came from:

1. Correct measurement boundaries.
2. Identifying scheduler preemption.
3. Separating CPU affinity from CPU isolation.
4. Reducing unrelated work on benchmark CPUs.
5. Using busy polling when lower tail latency justified dedicating additional CPU.

## Limitations

- Most experiments were run on a shared or virtualized Linux environment rather than dedicated bare metal.
- Loopback UDP does not model a physical NIC, interrupt moderation, DMA, RSS, or a real network.
- Sender-TSC measurements are send-attempt-to-book measurements, not exchange-to-book or wire-to-book measurements.
- Sender timestamps increased the SPSC slot from 64 to 128 bytes, so version-2 trace results are not directly comparable with historical version-1 traces.
- Busy polling intentionally consumes substantial CPU.
- Results are specific to the captured data, selected windows, compiler, machine, and workload rate.

## Key conclusions

- Real order-book reconstruction was validated over 268.7 million ITCH messages.
- A lock-free queue did not eliminate tail latency when the parser CPU was shared with unrelated processes.
- CPU affinity alone was insufficient for predictable latency.
- Quieting the benchmark cores reduced receive-return-to-book p99.9 from milliseconds to microseconds in the controlled baseline.
- recvmmsg provided only modest, workload-dependent CPU savings.
- Busy polling substantially improved send-to-book tail latency at 300K messages/s, but consumed approximately 2.4 times the RX CPU.
- More aggressive compiler optimization, PGO, and manual function ordering did not automatically improve this pointer-heavy workload.
