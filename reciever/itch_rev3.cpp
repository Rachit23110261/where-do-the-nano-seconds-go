// itch_rev3.cpp - two-thread ITCH receiver + order book + FLIGHT RECORDER.
//
//   Thread A (rx):     recv -> t_rx=tsc() -> validate -> seq check -> push Slot
//   Thread B (parse):  pop -> t_deq=tsc() -> book.apply -> t_book=tsc()
//                      -> push Trace{t_send,t_rx,t_deq,t_book,type} into trace ring
//   Thread C (logger): drain trace ring -> big fwrite() batches -> trace file
//
// Hot-path rules: no printf, no file I/O, no allocation, never block on the
// trace ring (if it is full the record is dropped and counted).
//
// Stages (all in TSC cycles, converted to ns by the analyser):
//   queue  = t_deq  - t_rx    (copy + push + time waiting in SPSC + pop)
//   book   = t_book - t_deq   (order-book update)
//   total  = t_book - t_rx    (receive return -> book updated)
//   e2e    = t_book - t_send  (sender timestamp -> book updated; with --sender-tsc)
//
// Packet: [uint64 seq][optional uint64 sender TSC][uint16 len BE][ITCH msg]
// Build:  g++ -O2 -std=c++20 -Wall -Wextra -pthread -I../spsc -I../orderbook
//         -o itch_rev3 itch_rev3.cpp
// Usage:  ./itch_rev3 <port> [--rcvbuf N] [--rx-cpu C] [--parse-cpu C]
//                     [--log-cpu C] [--mlock] [--trace FILE] [--sample K]
//                     [--sender-tsc] [--no-trace]

#include "../spsc/spsc.hpp"
#include "../orderbook/orderbook.hpp"
#include "tsc.hpp"

#include <arpa/inet.h>
#include <netinet/in.h>
#include <pthread.h>
#include <sys/mman.h>
#include <sys/resource.h>
#include <sys/socket.h>
#include <sys/uio.h>
#include <unistd.h>

#include <array>
#include <atomic>
#include <cerrno>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <memory>
#include <stdexcept>
#include <string>
#include <thread>
#include <vector>
#include <time.h>

namespace {

constexpr std::size_t kMaxMsg    = 55;          // largest ITCH 5.0 msg is 50 bytes
constexpr std::size_t kQueueCap  = 1 << 16;     // 65,536 slots
constexpr std::size_t kTraceCap  = 1 << 20;     // 1,048,576 x 40 B = 40 MB
constexpr std::size_t kLogBatch  = 1 << 16;     // records per fwrite

enum class RxMode { Recv, Recvmmsg, BusyPoll };
constexpr unsigned kMaxBatch = 64;

struct alignas(64) Slot {
    uint64_t t_send, t_rx;
    uint8_t  len;
    uint8_t  msg[kMaxMsg];
};
static_assert(sizeof(Slot) == 128, "Slot with dual timestamps spans two cache lines");

struct Trace {                                   // 40 bytes, matches analyser dtype
    uint64_t t_send, t_rx, t_deq, t_book;
    uint8_t  type;
    uint8_t  pad[7];
};
static_assert(sizeof(Trace) == 40, "Trace layout is a file format");

struct TraceHeader {                             // 32 bytes at file start
    char     magic[8];                           // "ITCHTRC2"
    double   cycles_per_ns;
    uint64_t records;                            // patched at end
    uint64_t dropped;                            // patched at end
};
static_assert(sizeof(TraceHeader) == 32);

using Queue      = SPSCQueue<Slot, kQueueCap>;
using TraceQueue = SPSCQueue<Trace, kTraceCap>;

[[noreturn]] void die(const char* s) { std::perror(s); std::exit(1); }

inline void cpu_relax() {
#if defined(__x86_64__) || defined(__i386__)
    __builtin_ia32_pause();
#elif defined(__aarch64__)
    asm volatile("yield");
#endif
}

void pin_thread(std::thread& t, int cpu) {
    if (cpu < 0) return;
    cpu_set_t set; CPU_ZERO(&set); CPU_SET(cpu, &set);
    if (int rc = pthread_setaffinity_np(t.native_handle(), sizeof set, &set))
        std::fprintf(stderr, "pin cpu %d failed: %s\n", cpu, std::strerror(rc));
}

struct Args {
    uint16_t port = 0;
    int rcvbuf = 0, rx_cpu = -1, parse_cpu = -1, log_cpu = -1;
    bool mlock = false;
    std::string trace = "trace.bin";
    uint64_t sample = 1;                         // record every K-th message
    RxMode rx_mode = RxMode::Recv;
    unsigned batch = 16;
    uint64_t expect = 0;                         // 0 means idle-timeout shutdown
    bool sender_tsc = false;
    bool trace_enabled = true;
};

Args parse_args(int argc, char** argv) {
    if (argc < 2) {
        std::fprintf(stderr, "usage: %s <port> [--rcvbuf N] [--rx-cpu C] [--parse-cpu C] "
                             "[--log-cpu C] [--mlock] [--trace FILE] [--sample K] "
                             "[--rx-mode recv|recvmmsg|busy-poll] "
                             "[--batch N] [--expect N] [--sender-tsc] [--no-trace]\n", argv[0]);
        std::exit(2);
    }
    Args a; a.port = uint16_t(std::stoul(argv[1]));
    for (int i = 2; i < argc; ++i) {
        std::string o = argv[i];
        if (o == "--mlock") { a.mlock = true; continue; }
        if (o == "--sender-tsc") { a.sender_tsc = true; continue; }
        if (o == "--no-trace") { a.trace_enabled = false; continue; }
        if (i + 1 >= argc) { std::fprintf(stderr, "missing value for %s\n", o.c_str()); std::exit(2); }
        if      (o == "--rcvbuf")    a.rcvbuf    = std::stoi(argv[++i]);
        else if (o == "--rx-cpu")    a.rx_cpu    = std::stoi(argv[++i]);
        else if (o == "--parse-cpu") a.parse_cpu = std::stoi(argv[++i]);
        else if (o == "--log-cpu")   a.log_cpu   = std::stoi(argv[++i]);
        else if (o == "--trace")     { a.trace = argv[++i]; a.trace_enabled = true; }
        else if (o == "--sample")    a.sample    = std::max<uint64_t>(1, std::stoull(argv[++i]));
        else if (o == "--rx-mode") {
            const std::string mode = argv[++i];
            if (mode == "recv") {
                a.rx_mode = RxMode::Recv;
            } else if (mode == "recvmmsg") {
                a.rx_mode = RxMode::Recvmmsg;
            } else if (mode == "busy-poll") {
                a.rx_mode = RxMode::BusyPoll;
            } else {
                std::fprintf(stderr,
                             "--rx-mode must be recv, recvmmsg, or busy-poll\n");
                std::exit(2);
            }
        }
        else if (o == "--batch") {
            try {
                const std::string value = argv[++i];
                std::size_t used = 0;
                const auto n = std::stoul(value, &used);
                if (used != value.size() || n == 0 || n > kMaxBatch)
                    throw std::invalid_argument("batch");
                a.batch = static_cast<unsigned>(n);
            } catch (const std::exception&) {
                std::fprintf(stderr, "--batch must be an integer from 1 to %u\n",
                             kMaxBatch);
                std::exit(2);
            }
        }
        else if (o == "--expect") {
            try {
                const std::string value = argv[++i];
                if (value.empty() || value.front() == '-')
                    throw std::invalid_argument("expect");

                std::size_t used = 0;
                const auto n = std::stoull(value, &used);

                if (used != value.size() || n == 0)
                    throw std::invalid_argument("expect");

                a.expect = n;
            } catch (const std::exception&) {
                std::fprintf(stderr,
                             "--expect must be a positive integer\n");
                std::exit(2);
            }
        }
        else { std::fprintf(stderr, "unknown option %s\n", o.c_str()); std::exit(2); }
    }
    return a;
}

int open_socket(const Args& a) {
    int fd = socket(AF_INET, SOCK_DGRAM, 0);
    if (fd < 0) die("socket");
    if (a.rcvbuf > 0 && setsockopt(fd, SOL_SOCKET, SO_RCVBUF, &a.rcvbuf, sizeof a.rcvbuf)) die("SO_RCVBUF");
    int actual = 0; socklen_t sl = sizeof actual;
    getsockopt(fd, SOL_SOCKET, SO_RCVBUF, &actual, &sl);
    std::printf("SO_RCVBUF actual = %d bytes\n", actual);
    timeval tv{2, 0};
    if (setsockopt(fd, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof tv) != 0)
        die("SO_RCVTIMEO");
    sockaddr_in addr{};
    addr.sin_family = AF_INET;
    addr.sin_port = htons(a.port);
    addr.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    if (bind(fd, reinterpret_cast<sockaddr*>(&addr), sizeof addr)) die("bind");
    return fd;
}

// ---- Thread A: receive ---------------------------------------------------------
struct RxStats {
    uint64_t received = 0, lost = 0, reordered = 0, malformed = 0, expected = 0;
    uint64_t first_seq = UINT64_MAX, queue_full = 0, max_depth = 0;
    uint64_t t_first = 0, t_last = 0;
    std::atomic<bool> traffic_started{false};
    uint64_t datagrams = 0;
    uint64_t receive_calls = 0;
    uint64_t receive_attempts = 0;
    uint64_t empty_polls = 0;
    uint64_t busy_poll_pauses = 0;
    uint64_t rx_cpu_ns = 0;
    uint64_t involuntary_context_switches = 0;
    std::array<uint64_t, kMaxBatch + 1> batch_hist{};
};

static uint64_t thread_cpu_ns() {
    timespec ts{};
    if (clock_gettime(CLOCK_THREAD_CPUTIME_ID, &ts) != 0)
        die("CLOCK_THREAD_CPUTIME_ID");
    return uint64_t(ts.tv_sec) * 1'000'000'000ULL + uint64_t(ts.tv_nsec);
}

static uint64_t thread_involuntary_context_switches() {
    rusage usage{};
    if (getrusage(RUSAGE_THREAD, &usage) != 0)
        die("getrusage(RUSAGE_THREAD)");
    return static_cast<uint64_t>(usage.ru_nivcsw);
}

void rx_loop(int fd, Queue& q, std::atomic<bool>& rx_done, RxStats& s,
             RxMode mode, unsigned batch, uint64_t expect, bool sender_tsc,
             bool trace_enabled) {
    constexpr std::size_t kDatagramBuffer = 2048;

    // Separate arrays: recvmmsg expects a contiguous mmsghdr array.
    // Allocate and initialize everything once, before the receive loop.
    alignas(64) std::array<
        std::array<uint8_t, kDatagramBuffer>, kMaxBatch> buffers{};
    std::array<iovec, kMaxBatch> iov{};
    std::array<mmsghdr, kMaxBatch> hdrs{};

    for (unsigned i = 0; i < batch; ++i) {
        iov[i].iov_base = buffers[i].data();
        iov[i].iov_len = buffers[i].size();
        hdrs[i].msg_hdr.msg_iov = &iov[i];
        hdrs[i].msg_hdr.msg_iovlen = 1;
    }

    Slot slot{};

    auto consume = [&](const uint8_t* buf, std::size_t len,
                       bool truncated, uint64_t t_rx) {
        const std::size_t header_len = 10 + (sender_tsc ? 8 : 0);
        if (truncated || len > kDatagramBuffer || len < header_len + 1) {
            ++s.malformed;
            return;
        }

        const std::size_t len_offset = sender_tsc ? 16 : 8;
        const uint16_t n = uint16_t((uint16_t(buf[len_offset]) << 8) |
                                    buf[len_offset + 1]);
        if (len != header_len + n || n > kMaxMsg) {
            ++s.malformed;
            return;
        }

        // Minimum lengths needed by the current OrderBook::apply().
        // The socket framing check alone does not guarantee these.
        unsigned min_len = 11;
        const uint8_t* msg = buf + header_len;
        switch (msg[0]) {
            case 'R': min_len = 19; break;
            case 'A': min_len = 36; break;
            case 'F': min_len = 40; break;
            case 'E': min_len = 31; break;
            case 'C': min_len = 36; break;
            case 'X': min_len = 23; break;
            case 'D': min_len = 19; break;
            case 'U': min_len = 35; break;
        }
        if (n < min_len) {
            ++s.malformed;
            return;
        }

        uint64_t seq;
        std::memcpy(&seq, buf, sizeof seq);  // replayer's host byte order
        uint64_t t_send = 0;
        if (sender_tsc)
            std::memcpy(&t_send, buf + 8, sizeof t_send);

        if (s.received == 0) {
            s.first_seq = seq;
            s.t_first = tscx::mono_ns();
            s.traffic_started.store(true, std::memory_order_release);
            if (seq != 0) {
                std::fprintf(stderr, "WARNING: first seq = %llu\n",
                             static_cast<unsigned long long>(seq));
            }
        }

        if (seq >= s.expected) {
            s.lost += seq - s.expected;
            s.expected = seq + 1;
        } else {
            // Could be late or duplicated. Do not silently erase a gap.
            ++s.reordered;
        }

        slot.t_send = t_send;
        slot.t_rx = t_rx;
        slot.len = static_cast<uint8_t>(n);
        std::memcpy(slot.msg, msg, n);

        if (!q.try_push(slot)) {
            ++s.queue_full;
            while (!q.try_push(slot))
                cpu_relax();
        }

        if ((s.received & 1023) == 0) {
            const uint64_t depth = q.size_approx();
            if (depth > s.max_depth)
                s.max_depth = depth;
        }

        ++s.received;
    };

    bool cpu_started = false;
    uint64_t cpu_start = 0;

    // Used only when --expect was not supplied.
    uint64_t last_datagram_ns = 0;
    uint64_t empty_check_counter = 0;
    constexpr uint64_t kIdleExitNs = 2'000'000'000ULL;
    const uint64_t involuntary_cs_start =
        thread_involuntary_context_switches();

    for (;;) {
        int count = -1;
        std::size_t single_len = 0;

        ++s.receive_attempts;

        if (mode == RxMode::Recv) {
            const ssize_t len = recv(
                fd,
                buffers[0].data(),
                buffers[0].size(),
                MSG_TRUNC);

            if (len >= 0) {
                count = 1;
                single_len = static_cast<std::size_t>(len);
            }
        } else if (mode == RxMode::Recvmmsg) {
            count = recvmmsg(
                fd,
                hdrs.data(),
                batch,
                MSG_WAITFORONE | MSG_TRUNC,
                nullptr);
        } else {
            // User-space polling: never sleep waiting for the socket.
            const ssize_t len = recv(
                fd,
                buffers[0].data(),
                buffers[0].size(),
                MSG_DONTWAIT | MSG_TRUNC);

            if (len >= 0) {
                count = 1;
                single_len = static_cast<std::size_t>(len);
            }
        }

        if (count < 0) {
            if (errno == EINTR) continue;
            if (errno == EAGAIN || errno == EWOULDBLOCK) {
                if (mode != RxMode::BusyPoll) {
                    // Blocking recv/recvmmsg: SO_RCVTIMEO expired.
                    if (s.datagrams != 0)
                        break;

                    // Receiver started before the sender.
                    continue;
                }

                // Busy-poll mode.
                ++s.empty_polls;
                ++s.busy_poll_pauses;
                cpu_relax();

                if (expect != 0) {
                    // With --expect, keep polling until the requested
                    // number arrives. A benchmark-side timeout should
                    // terminate a broken run.
                    continue;
                }

                // General mode without --expect: periodically check
                // whether traffic has been idle for two seconds.
                if (s.datagrams != 0 &&
                    (++empty_check_counter & 4095ULL) == 0) {
                    const uint64_t now = tscx::mono_ns();

                    if (now - last_datagram_ns >= kIdleExitNs)
                        break;
                }

                continue;
            }

            die(mode == RxMode::Recv
                    ? "recv"
                    : mode == RxMode::Recvmmsg
                          ? "recvmmsg"
                          : "busy-poll recv");
        }

        if (count == 0)
            continue;

        // Timestamp immediately after the receive call returns. All entries
        // in a batch share it, so earlier entries count toward later ones.
        const uint64_t t_rx = trace_enabled ? tscx::tsc() : 0;

        if (!cpu_started) {
            cpu_start = thread_cpu_ns();
            cpu_started = true;
        }

        if (expect == 0)
            last_datagram_ns = tscx::mono_ns();
        empty_check_counter = 0;

        ++s.receive_calls;
        s.datagrams += static_cast<unsigned>(count);
        ++s.batch_hist[static_cast<unsigned>(count)];

        if (mode == RxMode::Recvmmsg) {
            for (int i = 0; i < count; ++i) {
                consume(
                    buffers[i].data(),
                    hdrs[i].msg_len,
                    (hdrs[i].msg_hdr.msg_flags & MSG_TRUNC) != 0,
                    t_rx);
            }
        } else {
            const bool truncated = single_len > buffers[0].size();
            consume(buffers[0].data(), single_len, truncated, t_rx);
        }

        if (expect != 0 && s.received >= expect)
            break;
    }

    if (cpu_started)
        s.rx_cpu_ns = thread_cpu_ns() - cpu_start;
    s.involuntary_context_switches =
        thread_involuntary_context_switches() - involuntary_cs_start;
    s.t_last = tscx::mono_ns();
    rx_done.store(true, std::memory_order_release);
}

const char* rx_mode_name(RxMode mode) {
    switch (mode) {
        case RxMode::Recv:
            return "recv";
        case RxMode::Recvmmsg:
            return "recvmmsg";
        case RxMode::BusyPoll:
            return "busy-poll";
    }

    return "unknown";
}

// ---- Thread B: parse + book + trace -------------------------------------------------
struct ParseStats {
    std::array<uint64_t, 256> counts{};
    uint64_t parsed = 0, traced = 0, trace_dropped = 0;
    uint64_t parse_loop_iterations = 0, empty_queue_polls = 0;
    uint64_t parse_cpu_ns = 0;
    uint64_t parse_window_ns = 0;
    std::unique_ptr<itch::OrderBook> book = std::make_unique<itch::OrderBook>();
};

void parse_loop(Queue& q, TraceQueue* tq, bool trace_enabled,
                std::atomic<bool>& rx_done,
                std::atomic<bool>& parse_done,
                const std::atomic<bool>& traffic_started,
                uint64_t sample, ParseStats& p) {
    uint64_t cpu_start = 0;
    uint64_t wall_start = 0;
    bool measuring = false;
    Slot s;
    uint64_t k = 0;
    auto handle = [&](const Slot& sl) {
        const uint64_t t_deq = trace_enabled ? tscx::tsc() : 0; // T2: after pop
        p.book->apply(sl.msg);
        const uint64_t t_book = trace_enabled ? tscx::tsc() : 0; // T3: book updated
        p.counts[sl.msg[0]]++;
        ++p.parsed;
        if (trace_enabled && ++k == sample) {
            k = 0;
            Trace tr{sl.t_send, sl.t_rx, t_deq, t_book, sl.msg[0], {}};
            if (tq->try_push(tr)) ++p.traced; else ++p.trace_dropped;   // never block
        }
    };
    auto try_pop = [&](Slot& out) {
        ++p.parse_loop_iterations;
        if (q.try_pop(out))
            return true;
        ++p.empty_queue_polls;
        return false;
    };
    for (;;) {
        if (!measuring && traffic_started.load(std::memory_order_acquire)) {
            cpu_start = thread_cpu_ns();
            wall_start = tscx::mono_ns();
            measuring = true;
        }
        if (try_pop(s)) { handle(s); continue; }
        if (rx_done.load(std::memory_order_acquire)) {
            while (try_pop(s)) handle(s);
            break;
        }
        cpu_relax();
    }
    if (measuring) {
        p.parse_cpu_ns = thread_cpu_ns() - cpu_start;
        p.parse_window_ns = tscx::mono_ns() - wall_start;
    }
    parse_done.store(true, std::memory_order_release);
}

// ---- Thread C: logger (off the hot path) ------------------------------------------------
void log_loop(TraceQueue& tq, std::atomic<bool>& parse_done, FILE* f, uint64_t& written) {
    std::vector<Trace> batch(kLogBatch);
    size_t n = 0;
    Trace t;
    auto flush = [&] {
        if (n && std::fwrite(batch.data(), sizeof(Trace), n, f) != n) die("fwrite");
        written += n; n = 0;
    };
    for (;;) {
        bool got = false;
        while (n < kLogBatch && tq.try_pop(t)) { batch[n++] = t; got = true; }
        if (n == kLogBatch) flush();
        if (!got) {
            if (parse_done.load(std::memory_order_acquire)) {
                while (tq.try_pop(t)) { batch[n++] = t; if (n == kLogBatch) flush(); }
                flush();
                return;
            }
            usleep(200);          // logger may sleep: it is not latency-critical
        }
    }
}

}  // namespace

int main(int argc, char** argv) {
    Args a = parse_args(argc, argv);
    if (a.mlock && mlockall(MCL_CURRENT | MCL_FUTURE) != 0)
        std::perror("mlockall (continuing without it)");

    // ---- TSC sanity + calibration (before any traffic) ----
    const bool c_tsc = tscx::cpu_has_flag("constant_tsc");
    const bool n_tsc = tscx::cpu_has_flag("nonstop_tsc");
    std::printf("constant_tsc=%s nonstop_tsc=%s\n", c_tsc ? "yes" : "NO", n_tsc ? "yes" : "NO");
    if (!c_tsc || !n_tsc)
        std::fprintf(stderr, "WARNING: TSC may not be invariant; cross-core deltas are suspect\n");
    const double cpn = tscx::calibrate_tsc(200);
    const auto ov = tscx::tsc_overhead();
    std::printf("TSC: %.4f cycles/ns (%.3f GHz), tsc() overhead min=%llu mean=%.1f cycles (~%.1f ns)\n",
                cpn, cpn, (unsigned long long)ov.min_cycles, ov.mean_cycles, ov.mean_cycles / cpn);

    // ---- trace file ----
    FILE* f = nullptr;
    TraceHeader h{};
    if (a.trace_enabled) {
        f = std::fopen(a.trace.c_str(), "wb");
        if (!f) die("fopen trace");
        std::memcpy(h.magic, "ITCHTRC2", 8);
        h.cycles_per_ns = cpn;
        std::fwrite(&h, sizeof h, 1, f);
    }

    int fd = open_socket(a);
    auto q  = std::make_unique<Queue>();          // value-init touches pages now
    std::unique_ptr<TraceQueue> tq;
    if (a.trace_enabled)
        tq = std::make_unique<TraceQueue>();

    std::atomic<bool> rx_done{false}, parse_done{false};
    RxStats rs; ParseStats ps; uint64_t written = 0;

    if (a.trace_enabled) {
        std::printf("listening on 127.0.0.1:%u (trace -> %s, sample 1/%llu)\n",
                    a.port, a.trace.c_str(), (unsigned long long)a.sample);
    } else {
        std::printf("listening on 127.0.0.1:%u (trace disabled)\n", a.port);
    }
    std::fflush(stdout);

    std::thread logger;
    if (a.trace_enabled) {
        logger = std::thread(log_loop, std::ref(*tq), std::ref(parse_done),
                             f, std::ref(written));
        pin_thread(logger, a.log_cpu);
        pthread_setname_np(logger.native_handle(), "logger");
    }
    std::thread parser(parse_loop, std::ref(*q), tq.get(), a.trace_enabled,
                       std::ref(rx_done),
                       std::ref(parse_done), std::cref(rs.traffic_started),
                       a.sample, std::ref(ps));
    pin_thread(parser, a.parse_cpu);
    std::thread rx(rx_loop, fd, std::ref(*q), std::ref(rx_done), std::ref(rs),
                   a.rx_mode, a.batch, a.expect, a.sender_tsc,
                   a.trace_enabled);
    pin_thread(rx, a.rx_cpu);
    pthread_setname_np(parser.native_handle(), "parse");
    pthread_setname_np(rx.native_handle(),     "rx");

    rx.join(); parser.join();
    if (logger.joinable()) logger.join();
    close(fd);

    std::printf(
                "rx mode=%s batch_limit=%u expect=%llu sender_tsc=%s "
                "attempts=%llu successful_calls=%llu datagrams=%llu "
                "datagrams_per_call=%.3f rx_cpu_ns_per_datagram=%.1f\n",
                rx_mode_name(a.rx_mode),
                a.rx_mode == RxMode::Recvmmsg ? a.batch : 1u,
                static_cast<unsigned long long>(a.expect),
                a.sender_tsc ? "enabled" : "disabled",
                static_cast<unsigned long long>(rs.receive_attempts),
                static_cast<unsigned long long>(rs.receive_calls),
                static_cast<unsigned long long>(rs.datagrams),
                rs.receive_calls
                    ? double(rs.datagrams) / double(rs.receive_calls)
                    : 0.0,
                rs.datagrams
                    ? double(rs.rx_cpu_ns) / double(rs.datagrams)
                    : 0.0);

    std::printf(
        "rx empty_polls=%llu busy_poll_pauses=%llu "
        "involuntary_context_switches=%llu\n",
        static_cast<unsigned long long>(rs.empty_polls),
        static_cast<unsigned long long>(rs.busy_poll_pauses),
        static_cast<unsigned long long>(rs.involuntary_context_switches));

    std::printf("rx batch histogram:");
    for (unsigned n = 1; n <= kMaxBatch; ++n) {
        if (rs.batch_hist[n])
            std::printf(" %u:%llu", n,
                        static_cast<unsigned long long>(rs.batch_hist[n]));
    }
    std::putchar('\n');

    std::printf(
        "parse_cpu_ns=%llu parse_cpu_ns_per_message=%.1f "
        "parse_cpu_utilization_pct=%.1f\n",
        static_cast<unsigned long long>(ps.parse_cpu_ns),
        ps.parsed ? double(ps.parse_cpu_ns) / double(ps.parsed) : 0.0,
        ps.parse_window_ns
            ? 100.0 * double(ps.parse_cpu_ns) / double(ps.parse_window_ns)
            : 0.0);

    std::printf(
        "parse_loop_iterations=%llu messages_processed=%llu "
        "empty_queue_polls=%llu empty_polls_per_message=%.2f\n",
        static_cast<unsigned long long>(ps.parse_loop_iterations),
        static_cast<unsigned long long>(ps.parsed),
        static_cast<unsigned long long>(ps.empty_queue_polls),
        ps.parsed ? double(ps.empty_queue_polls) / double(ps.parsed) : 0.0);

    if (f) {
        h.records = written; h.dropped = ps.trace_dropped;
        std::fseek(f, 0, SEEK_SET);
        std::fwrite(&h, sizeof h, 1, f);
        std::fclose(f);
    }

    const double elapsed_secs = (rs.t_last - rs.t_first) / 1e9;
    const double secs = elapsed_secs - (a.expect == 0 ? 2.0 : 0.0);
    const auto& b = ps.book->stats();
    std::printf("received   = %llu\n", (unsigned long long)rs.received);
    std::printf("parsed     = %llu %s\n", (unsigned long long)ps.parsed,
                ps.parsed == rs.received ? "(== received, OK)" : "(MISMATCH!)");
    std::printf("lost       = %llu (%.4f%%)  reordered=%llu  malformed=%llu\n",
                (unsigned long long)rs.lost, rs.expected ? 100.0 * rs.lost / rs.expected : 0.0,
                (unsigned long long)rs.reordered, (unsigned long long)rs.malformed);
    std::printf("queue_full = %llu   max_depth ~ %llu / %zu\n",
                (unsigned long long)rs.queue_full, (unsigned long long)rs.max_depth, kQueueCap);
    std::printf("rate       = %.0f msg/s\n", secs > 0 ? rs.received / secs : 0.0);
    std::printf("book: updates=%llu missing_ref=%llu over_exec=%llu dup_ref=%llu crossed=%llu live=%zu\n",
                (unsigned long long)b.applied, (unsigned long long)b.missing_ref,
                (unsigned long long)b.over_exec, (unsigned long long)b.dup_ref,
                (unsigned long long)b.crossed, ps.book->live_orders());
    if (a.trace_enabled) {
        std::printf("trace: written=%llu dropped=%llu -> %s\n",
                    (unsigned long long)written,
                    (unsigned long long)ps.trace_dropped, a.trace.c_str());
    } else {
        std::printf("trace: disabled written=0 dropped=0\n");
    }
}
