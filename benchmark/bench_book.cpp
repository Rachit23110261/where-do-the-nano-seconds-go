// Offline ITCH replay benchmark.
//
// Setup:
//   preload records, construct book, replay prefix.
//
// Timed:
//   apply the measured window, in original event order.
//
// Afterwards:
//   check counters and compare final-state fingerprints.
//
// No UDP, queues, pacing, logging thread, or per-message timestamps.

#include "orderbook.hpp"

#include <sched.h>

#include <charconv>
#include <chrono>
#include <cstdint>
#include <cstdio>
#include <fstream>
#include <limits>
#include <stdexcept>
#include <string>
#include <string_view>
#include <system_error>
#include <vector>
#include <array>
#include <algorithm>
#include <x86intrin.h>

static inline uint64_t read_tsc() {
    unsigned aux;
    return __rdtscp(&aux);
}

struct HandlerSamples {
    std::vector<uint64_t> cycles;
};

static double percentile(std::vector<uint64_t> v, double p) {
    if (v.empty())
        return 0.0;

    std::sort(v.begin(), v.end());

    const std::size_t index =
        static_cast<std::size_t>((p / 100.0) * (v.size() - 1));

    return static_cast<double>(v[index]);
}

struct Args {
    std::string path;
    uint64_t start = 0;
    uint64_t count = 5'000'000;
    uint64_t repeat = 5;
    int cpu = -1;
    bool handlers = false;
};

struct Message {
    std::size_t offset;
    uint16_t length;
};

struct Input {
    std::vector<uint8_t> bytes;
    std::vector<Message> messages;
};

uint64_t number(std::string_view text) {
    uint64_t value = 0;
    const auto [end, ec] =
        std::from_chars(text.data(), text.data() + text.size(), value);

    if (ec != std::errc{} || end != text.data() + text.size())
        throw std::runtime_error("invalid integer: " + std::string(text));

    return value;
}

Args parse_args(int argc, char** argv) {
    if (argc < 2) {
        throw std::runtime_error(
            "usage: bench_book file.itch "
            "[--start N] [--count N] [--repeat N] [--cpu C] "
            "[--handlers]");
    }

    Args a;
    a.path = argv[1];

    for (int i = 2; i < argc; ++i) {
        const std::string option = argv[i];

        if (option == "--handlers") {
            a.handlers = true;
            continue;
        }

        if (i + 1 >= argc)
            throw std::runtime_error("missing value for " + option);

        const uint64_t value = number(argv[++i]);

        if (option == "--start") {
            a.start = value;
        } else if (option == "--count") {
            a.count = value;
        } else if (option == "--repeat") {
            a.repeat = value;
        } else if (option == "--cpu") {
            if (value >= CPU_SETSIZE)
                throw std::runtime_error("CPU exceeds CPU_SETSIZE");
            a.cpu = static_cast<int>(value);
        } else {
            throw std::runtime_error("unknown option: " + option);
        }
    }

    if (!a.count || !a.repeat)
        throw std::runtime_error("count and repeat must be positive");

    if (a.start > std::numeric_limits<uint64_t>::max() - a.count)
        throw std::runtime_error("start + count overflows");

    return a;
}

void pin_cpu(int cpu) {
    if (cpu < 0)
        return;

    cpu_set_t set;
    CPU_ZERO(&set);
    CPU_SET(cpu, &set);

    if (sched_setaffinity(0, sizeof(set), &set) != 0)
        throw std::system_error(
            errno, std::generic_category(), "sched_setaffinity");
}

// Minimum bytes required by the existing apply() implementation.
// This protects its field accesses; it is not a complete ITCH validator.
std::size_t required_length(uint8_t type) {
    switch (type) {
        case 'R': return 19;
        case 'A': return 36;
        case 'F': return 40;
        case 'E': return 31;
        case 'C': return 36;
        case 'X': return 23;
        case 'D': return 19;
        case 'U': return 35;
        default:  return 11; // common ITCH header
    }
}

Input preload(const Args& a) {
    std::ifstream file(a.path, std::ios::binary);
    if (!file)
        throw std::runtime_error("cannot open " + a.path);

    // Detect accidental compressed input.
    unsigned char magic[2]{};
    file.read(reinterpret_cast<char*>(magic), 2);
    if (file.gcount() == 2 && magic[0] == 0x1f && magic[1] == 0x8b)
        throw std::runtime_error("gzip input: decompress first");

    file.clear();
    file.seekg(0);
    if (!file)
        throw std::runtime_error("cannot rewind input");

    Input input;
    const uint64_t wanted = a.start + a.count;

    for (uint64_t i = 0; i < wanted; ++i) {
        unsigned char prefix[2]{};
        file.read(reinterpret_cast<char*>(prefix), 2);

        if (file.gcount() != 2)
            throw std::runtime_error(
                "input ends before requested window at message " +
                std::to_string(i));

        const uint16_t n = static_cast<uint16_t>(
            (uint16_t(prefix[0]) << 8) | prefix[1]);

        if (!n)
            throw std::runtime_error("zero-length message");

        const std::size_t offset = input.bytes.size();
        if (n > input.bytes.max_size() - offset)
            throw std::runtime_error("input buffer too large");

        input.bytes.resize(offset + n);
        file.read(
            reinterpret_cast<char*>(input.bytes.data() + offset), n);

        if (file.gcount() != n)
            throw std::runtime_error(
                "truncated body at message " + std::to_string(i));

        if (n < required_length(input.bytes[offset]))
            throw std::runtime_error(
                "short ITCH message at index " + std::to_string(i));

        input.messages.push_back({offset, n});
    }

    return input;
}

void check_book(const itch::OrderBook& book, const char* phase) {
    const auto& s = book.stats();

    if (s.missing_ref || s.over_exec || s.dup_ref) {
        throw std::runtime_error(
            std::string(phase) +
            ": nonzero missing_ref, over_exec, or dup_ref");
    }
}

int main(int argc, char** argv) {
    try {
        const Args a = parse_args(argc, argv);
        pin_cpu(a.cpu);

        // All file I/O and framing happen before timing.
        const Input input = preload(a);
        const std::size_t start = static_cast<std::size_t>(a.start);
        const std::size_t end = input.messages.size();

        auto apply_range = [&] (itch::OrderBook& book,
                               std::size_t first,
                               std::size_t last) {
            for (std::size_t i = first; i < last; ++i)
                book.apply(input.bytes.data() + input.messages[i].offset);
        };

        std::array<HandlerSamples, 256> handler_samples;
        HandlerSamples add_existing;
        HandlerSamples add_new;
        HandlerSamples delete_level_survives;
        HandlerSamples delete_level_removed;
        auto measure_handlers = [&] (itch::OrderBook& book,
                                    std::size_t first,
                                    std::size_t last) {
            for (std::size_t i = first; i < last; ++i) {
                const auto* msg =
                    input.bytes.data() + input.messages[i].offset;
                const uint8_t type = msg[0];

                bool existing_level = false;
                bool removes_level = false;

                if (type == 'A') {
                    const uint16_t locate = itch::be16(msg + 1);
                    const char side = char(msg[19]);
                    const uint32_t price = itch::be32(msg + 32);
                    existing_level =
                        book.has_price_level(locate, side, price);
                } else if (type == 'D') {
                    const uint64_t ref = itch::be64(msg + 11);
                    itch::OrderBook::OrderInfo info;
                    if (!book.get_order(ref, info))
                        throw std::runtime_error(
                            "D missing ref during benchmark");

                    const uint64_t level_before = book.price_level_shares(
                        info.locate, info.side, info.price);
                    removes_level = level_before == info.shares;
                }

                const uint64_t t0 = read_tsc();
                book.apply(msg);
                const uint64_t t1 = read_tsc();

                switch (type) {
                    case 'F':
                    case 'E':
                    case 'C':
                    case 'X':
                    case 'U':
                        handler_samples[type].cycles.push_back(t1 - t0);
                        break;
                    default:
                        break;
                }

                if (type == 'A') {
                    (existing_level ? add_existing : add_new)
                        .cycles.push_back(t1 - t0);
                } else if (type == 'D') {
                    (removes_level ? delete_level_removed
                                   : delete_level_survives)
                        .cycles.push_back(t1 - t0);
                }
            }
        };

        // Untimed warm-up with a disposable book.
        // This does NOT guarantee a fully cache-resident working set.
        {
            itch::OrderBook warm;
            apply_range(warm, 0, end);
            check_book(warm, "warm-up");
        }

        uint64_t expected_hash = 0;
        uint64_t expected_updates = 0;
        uint64_t expected_crossed = 0;
        std::size_t expected_live = 0;

        std::puts(
            "repeat,messages,book_updates,elapsed_ns,ns_per_message,"
            "messages_per_second,live_orders,crossed_updates,fingerprint");

        for (uint64_t rep = 0; rep < a.repeat; ++rep) {
            // Fresh state for EVERY repetition.
            itch::OrderBook book;
            apply_range(book, 0, start);
            check_book(book, "prefix");

            const uint64_t updates_before = book.stats().applied;
            const uint64_t crossed_before = book.stats().crossed;

            const auto t0 = std::chrono::steady_clock::now();
            apply_range(book, start, end);
            const auto t1 = std::chrono::steady_clock::now();

            // Everything below is outside the measured interval.
            check_book(book, "measured window");

            const uint64_t updates =
                book.stats().applied - updates_before;
            const uint64_t crossed =
                book.stats().crossed - crossed_before;
            const uint64_t hash = book.fingerprint();
            const std::size_t live = book.live_orders();

            if (rep == 0) {
                expected_hash = hash;
                expected_updates = updates;
                expected_crossed = crossed;
                expected_live = live;
            } else if (hash != expected_hash ||
                       updates != expected_updates ||
                       crossed != expected_crossed ||
                       live != expected_live) {
                throw std::runtime_error(
                    "final state differs between repetitions");
            }

            const auto elapsed =
                std::chrono::duration_cast<std::chrono::nanoseconds>(
                    t1 - t0).count();

            if (elapsed <= 0)
                throw std::runtime_error("invalid elapsed time");

            std::printf(
                "%llu,%llu,%llu,%lld,%.3f,%.0f,%zu,%llu,%016llx\n",
                static_cast<unsigned long long>(rep + 1),
                static_cast<unsigned long long>(a.count),
                static_cast<unsigned long long>(updates),
                static_cast<long long>(elapsed),
                double(elapsed) / double(a.count),
                double(a.count) * 1e9 / double(elapsed),
                live,
                static_cast<unsigned long long>(crossed),
                static_cast<unsigned long long>(hash));
        }

        if (a.handlers) {
            uint64_t best_tsc_overhead = UINT64_MAX;
            for (int i = 0; i < 100000; ++i) {
                const uint64_t t0 = read_tsc();
                const uint64_t t1 = read_tsc();
                best_tsc_overhead =
                    std::min(best_tsc_overhead, t1 - t0);
            }

            std::printf(
                "\nTSC pair minimum overhead: %llu cycles\n",
                static_cast<unsigned long long>(best_tsc_overhead));

            // Use a fresh book and restore the exact measured starting state.
            itch::OrderBook book;
            apply_range(book, 0, start);
            check_book(book, "handler prefix");

            // Reserve sample storage before timing. Only measured types and
            // the four A/D categories need sample vectors.
            const char types[] = {'F', 'E', 'C', 'X', 'U'};
            for (char type : types)
                handler_samples[static_cast<unsigned char>(type)]
                    .cycles.reserve(a.count / 4);
            add_existing.cycles.reserve(a.count / 4);
            add_new.cycles.reserve(a.count / 4);
            delete_level_survives.cycles.reserve(a.count / 4);
            delete_level_removed.cycles.reserve(a.count / 4);

            measure_handlers(book, start, end);
            check_book(book, "handler measurement");

            auto print_samples = [](const char* name,
                                    const std::vector<uint64_t>& samples) {
                if (samples.empty())
                    return;
                const double p50 = percentile(samples, 50.0);
                const double p99 = percentile(samples, 99.0);
                const double p999 = percentile(samples, 99.9);
                const uint64_t maximum =
                    *std::max_element(samples.begin(), samples.end());

                std::printf(
                    "%s,%zu,%.0f,%.0f,%.0f,%llu\n",
                    name,
                    samples.size(),
                    p50,
                    p99,
                    p999,
                    static_cast<unsigned long long>(maximum));
            };

            std::printf(
                "\n"
                "type,count,p50_cycles,p99_cycles,p99.9_cycles,max_cycles\n");
            print_samples("A_existing_level", add_existing.cycles);
            print_samples("A_new_level", add_new.cycles);
            for (char type : types)
                print_samples(
                    std::string(1, type).c_str(),
                    handler_samples[static_cast<unsigned char>(type)].cycles);
            print_samples("D_level_survives", delete_level_survives.cycles);
            print_samples("D_level_removed", delete_level_removed.cycles);
        }

        return 0;
    } catch (const std::exception& e) {
        std::fprintf(stderr, "bench_book: %s\n", e.what());
        return 1;
    }
}
