// itch_replay.cpp - Replay a NASDAQ ITCH 5.0 file over UDP.
//
// UDP payload per datagram (legacy):
//   [uint64 seq (host byte order)][uint16 len (big-endian)][ITCH message]
// With --timestamp, an additional host-order uint64 TSC is inserted after seq.
//
// Build:
//   g++ -O2 -std=c++20 -Wall -Wextra -o itch_replay itch_replay.cpp
// Usage:
//   ./itch_replay <file.itch> <dst_ip> <dst_port> [--rate N] [--count N] [--cpu C]
//     --rate N   messages/sec (0 = as fast as possible, default)
//     --count N  stop after N messages (default: whole file)
//     --cpu C    pin this process to CPU core C
//     --timestamp include a TSC timestamp immediately before each send attempt
//     --send-batch N  unpaced sendmmsg batches (N = 8, 16, or 32)

#ifndef _GNU_SOURCE
#define _GNU_SOURCE
#endif
#include "send_batch.hpp"

#include <arpa/inet.h>
#include <fcntl.h>
#include <netinet/in.h>
#include <sched.h>
#include <sys/mman.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <unistd.h>

#include <cerrno>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <ctime>
#include <stdexcept>
#include <string>

#if defined(__x86_64__) || defined(__i386__)
#include <x86intrin.h>
#endif

namespace {

constexpr size_t kMaxPayload = 2048;   // largest ITCH 5.0 msg is ~50 bytes; plenty of headroom
constexpr size_t kSeqBytes   = 8;
constexpr size_t kTimestampBytes = 8;
constexpr size_t kLenBytes   = 2;

[[noreturn]] void die(const char* what) {
    std::perror(what);
    std::exit(1);
}

inline uint64_t now_ns() {
    timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return uint64_t(ts.tv_sec) * 1'000'000'000ull + uint64_t(ts.tv_nsec);
}

inline uint64_t read_tsc() {
#if defined(__x86_64__) || defined(__i386__)
    _mm_lfence();
    unsigned aux;
    const uint64_t value = __rdtscp(&aux);
    _mm_lfence();
    return value;
#else
    return now_ns();
#endif
}

inline void cpu_relax() {
#if defined(__x86_64__) || defined(__i386__)
    __builtin_ia32_pause();
#elif defined(__aarch64__)
    asm volatile("yield");
#endif
}

struct Args {
    const char* path = nullptr;
    const char* ip   = nullptr;
    uint16_t    port = 0;
    uint64_t    rate = 0;            // 0 = max speed
    uint64_t    count = UINT64_MAX;  // default: whole file
    int         cpu  = -1;           // -1 = don't pin
    bool        timestamp = false;   // add sender TSC to packet header
    unsigned    send_batch = 1;
};

void usage(const char* prog) {
    std::fprintf(stderr,
        "usage: %s <file.itch> <dst_ip> <dst_port> [--rate N] [--count N] [--cpu C] [--timestamp] [--send-batch 1|8|16|32]\n",
        prog);
    std::exit(2);
}

Args parse_args(int argc, char** argv) {
    if (argc < 4) usage(argv[0]);
    Args a;
    a.path = argv[1];
    a.ip   = argv[2];
    a.port = static_cast<uint16_t>(std::stoul(argv[3]));
    for (int i = 4; i < argc; ++i) {
        std::string opt = argv[i];
        if (opt == "--timestamp") { a.timestamp = true; continue; }
        if (i + 1 >= argc) usage(argv[0]);
        if      (opt == "--rate")  a.rate  = std::stoull(argv[++i]);
        else if (opt == "--count") a.count = std::stoull(argv[++i]);
        else if (opt == "--cpu")   a.cpu   = std::stoi(argv[++i]);
        else if (opt == "--send-batch") {
            const std::string value = argv[++i];
            if (value == "1")
                a.send_batch = 1;
            else if (value == "8" || value == "16" || value == "32")
                a.send_batch = static_cast<unsigned>(std::stoul(value));
            else
                throw std::invalid_argument("--send-batch must be 1, 8, 16, or 32");
        }
        else usage(argv[0]);
    }

    if (a.send_batch > 1 && a.rate != 0)
        throw std::invalid_argument("send batches greater than 1 require --rate 0");

    return a;
}

void pin_to_cpu(int cpu) {
    cpu_set_t set;
    CPU_ZERO(&set);
    CPU_SET(cpu, &set);
    if (sched_setaffinity(0, sizeof(set), &set) != 0) die("sched_setaffinity");
}

// Map the whole file read-only. Returns pointer and sets size.
const uint8_t* map_file(const char* path, size_t& size) {
    int fd = open(path, O_RDONLY);
    if (fd < 0) die("open");
    struct stat st;
    if (fstat(fd, &st) != 0) die("fstat");
    size = static_cast<size_t>(st.st_size);
    if (size == 0) { std::fprintf(stderr, "empty file\n"); std::exit(1); }
    void* p = mmap(nullptr, size, PROT_READ, MAP_PRIVATE, fd, 0);
    if (p == MAP_FAILED) die("mmap");
    close(fd);                                   // mapping stays valid
    madvise(p, size, MADV_SEQUENTIAL);           // hint: we read front to back
    return static_cast<const uint8_t*>(p);
}

int make_udp_socket(const char* ip, uint16_t port, sockaddr_in& dst) {
    int fd = socket(AF_INET, SOCK_DGRAM, 0);
    if (fd < 0) die("socket");

    int sndbuf = 32 * 1024 * 1024;               // capped by net.core.wmem_max
    if (setsockopt(fd, SOL_SOCKET, SO_SNDBUF, &sndbuf, sizeof(sndbuf)) != 0)
        die("setsockopt(SO_SNDBUF)");

    std::memset(&dst, 0, sizeof(dst));
    dst.sin_family = AF_INET;
    dst.sin_port   = htons(port);
    if (inet_pton(AF_INET, ip, &dst.sin_addr) != 1) {
        std::fprintf(stderr, "bad IP: %s\n", ip);
        std::exit(1);
    }
    // connect() on UDP fixes the destination: lets us use send() and skips
    // a per-packet route lookup in the kernel.
    if (connect(fd, reinterpret_cast<sockaddr*>(&dst), sizeof(dst)) != 0) die("connect");
    return fd;
}

// Send one datagram, retrying while the kernel send buffer is full.
// Returns number of retries needed.
uint64_t send_all(int fd, uint8_t* pkt, size_t len, bool timestamp,
                  uint64_t& successful_calls) {
    uint64_t retries = 0;
    for (;;) {
        if (timestamp) {
            const uint64_t t_send = read_tsc();
            std::memcpy(pkt + kSeqBytes, &t_send, sizeof t_send);
        }
        ssize_t r = send(fd, pkt, len, 0);
        if (r == static_cast<ssize_t>(len)) {
            ++successful_calls;
            return retries;
        }
        if (r < 0 && (errno == ENOBUFS || errno == EAGAIN || errno == EINTR)) {
            ++retries;
            cpu_relax();
            continue;
        }
        if (r < 0 && errno == ECONNREFUSED) {
            // Loopback with no receiver bound yet: ICMP port unreachable.
            // Not fatal for a replayer; the datagram is simply dropped.
            return retries;
        }
        die("send");
    }
}

}  // namespace

int main(int argc, char** argv) try {
    Args a = parse_args(argc, argv);
    if (a.cpu >= 0) pin_to_cpu(a.cpu);

    size_t size = 0;
    const uint8_t* data = map_file(a.path, size);

    sockaddr_in dst{};
    int fd = make_udp_socket(a.ip, a.port, dst);
    SendBatch batch(
        fd,
        a.send_batch,
        a.timestamp ? &read_tsc : nullptr,
        kSeqBytes);

    alignas(64) uint8_t pkt[kMaxPayload];
    size_t   p        = 0;      // byte offset into file
    uint64_t seq      = 0;      // gap-free sequence number
    uint64_t retries  = 0;
    uint64_t successful_calls = 0;
    uint64_t partial_sends = 0;
    uint64_t bytes    = 0;

    const uint64_t gap_ns   = a.rate ? 1'000'000'000ull / a.rate : 0;
    const uint64_t start_ns = now_ns();

    while (p + kLenBytes <= size && seq < a.count) {
        // ---- framing: 2-byte big-endian length ----
        const uint16_t n = static_cast<uint16_t>((data[p] << 8) | data[p + 1]);
        if (n == 0 || p + kLenBytes + n > size) break;            // corrupt / truncated tail
        if (kSeqBytes + (a.timestamp ? kTimestampBytes : 0) + kLenBytes + n > kMaxPayload) {
            std::fprintf(stderr, "message too large at offset %zu (len=%u)\n", p, n);
            break;
        }

        // ---- build packet: [seq][(optional t_send)][len][msg] ----
        const size_t header_len = kSeqBytes +
            (a.timestamp ? kTimestampBytes : 0) + kLenBytes;
        std::memcpy(pkt, &seq, kSeqBytes);
        std::memcpy(pkt + header_len - kLenBytes, data + p, kLenBytes + n);
        const size_t pkt_len = header_len + n;

        // ---- pacing against an absolute schedule (no drift) ----
        if (gap_ns) {
            const uint64_t target = start_ns + seq * gap_ns;
            while (now_ns() < target) cpu_relax();
        }

        // ---- send ----
        if (a.send_batch > 1)
            batch.push(pkt, pkt_len);
        else
            retries += send_all(fd, pkt, pkt_len, a.timestamp,
                                successful_calls);

        bytes += pkt_len;
        ++seq;
        p += kLenBytes + n;
    }

    if (a.send_batch > 1) {
        batch.flush();
        // seq was the staged counter used to enforce --count. Report only
        // datagrams the kernel actually accepted.
        seq = batch.stats.sent;
        successful_calls = batch.stats.calls;
        partial_sends = batch.stats.partial;
        retries = batch.stats.retries;
    }

    const double secs = double(now_ns() - start_ns) / 1e9;
    std::printf("sent      = %llu msgs\n", static_cast<unsigned long long>(seq));
    std::printf("sender TSC timestamps = %s\n", a.timestamp ? "enabled" : "disabled");
    std::printf("bytes     = %llu\n",      static_cast<unsigned long long>(bytes));
    std::printf("elapsed   = %.3f s\n",    secs);
    std::printf("rate      = %.0f msg/s\n", secs > 0 ? double(seq) / secs : 0.0);
    if (a.send_batch == 1) {
        std::printf("send calls=%llu partial=0 retries=%llu\n",
                    static_cast<unsigned long long>(successful_calls),
                    static_cast<unsigned long long>(retries));
    } else {
        std::printf("sendmmsg batch=%u calls=%llu sent=%llu partial=%llu retries=%llu\n",
                    a.send_batch,
                    static_cast<unsigned long long>(successful_calls),
                    static_cast<unsigned long long>(batch.stats.sent),
                    static_cast<unsigned long long>(partial_sends),
                    static_cast<unsigned long long>(retries));
    }
    if (p < size && seq < a.count)
        std::printf("stopped at offset %zu of %zu (truncated tail?)\n", p, size);

    munmap(const_cast<uint8_t*>(data), size);
    close(fd);
    return 0;
} catch (const std::exception& e) {
    std::fprintf(stderr, "itch_replay: %s\n", e.what());
    return 1;
}
