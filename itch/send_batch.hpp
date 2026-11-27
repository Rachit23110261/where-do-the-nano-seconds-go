#pragma once

#include <sys/socket.h>
#include <sys/uio.h>

#include <array>
#include <cerrno>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <stdexcept>
#include <system_error>
#include <thread>

class SendBatch {
public:
    static constexpr unsigned capacity = 32;
    using Stamp = std::uint64_t (*)();

    struct Stats {
        std::uint64_t calls = 0;
        std::uint64_t sent = 0;
        std::uint64_t retries = 0;
        std::uint64_t partial = 0;
    } stats;

    SendBatch(int fd, unsigned batch_size, Stamp stamp = nullptr,
              std::size_t stamp_offset = 0)
        : fd_(fd), batch_size_(batch_size), stamp_(stamp),
          stamp_offset_(stamp_offset) {
        if (batch_size_ == 0 || batch_size_ > capacity)
            throw std::invalid_argument("send batch size must be 1 to 32");
    }

    SendBatch(const SendBatch&) = delete;
    SendBatch& operator=(const SendBatch&) = delete;

    void push(const void* packet, std::size_t len) {
        if (len == 0 || len > bytes_[0].size() ||
            (stamp_ && (stamp_offset_ > len || len - stamp_offset_ < 8))) {
            throw std::invalid_argument(
                "invalid batch packet length or timestamp offset");
        }

        // Own the bytes so the caller can reuse its packet buffer immediately.
        const unsigned i = pending_++;
        std::memcpy(bytes_[i].data(), packet, len);
        iov_[i] = {bytes_[i].data(), len};
        msgs_[i].msg_hdr.msg_iov = &iov_[i];
        msgs_[i].msg_hdr.msg_iovlen = 1;

        if (pending_ == batch_size_)
            flush();
    }

    void flush() {
        unsigned first = 0;
        unsigned failures = 0;

        while (first < pending_) {
            if (stamp_) {
                const auto ticks = stamp_();
                for (unsigned i = first; i < pending_; ++i) {
                    std::memcpy(bytes_[i].data() + stamp_offset_,
                                &ticks, sizeof ticks);
                }
            }

            const unsigned remaining = pending_ - first;
            const int n = sendmmsg(fd_, msgs_.data() + first, remaining, 0);

            if (n > 0) {
                ++stats.calls;
                stats.sent += static_cast<unsigned>(n);
                stats.partial += static_cast<unsigned>(n) < remaining;
                first += static_cast<unsigned>(n);
                failures = 0;
                continue;
            }

            const int err = n < 0 ? errno : EIO;
            if ((err == EINTR || err == EAGAIN || err == EWOULDBLOCK ||
                 err == ENOBUFS) && ++failures <= 1000) {
                ++stats.retries;
                if (err != EINTR)
                    std::this_thread::sleep_for(std::chrono::microseconds(50));
                continue;
            }

            // A fatal error may follow a successfully sent prefix. Do not
            // retry flush() after throwing, or that prefix could be duplicated.
            throw std::system_error(err, std::generic_category(), "sendmmsg");
        }

        pending_ = 0;
    }

private:
    int fd_;
    unsigned batch_size_;
    Stamp stamp_;
    std::size_t stamp_offset_;
    unsigned pending_ = 0;
    std::array<std::array<unsigned char, 2048>, capacity> bytes_{};
    std::array<iovec, capacity> iov_{};
    std::array<mmsghdr, capacity> msgs_{};
};
