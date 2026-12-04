// Copyright 2026 NeuraWin Tech AB
// Licensed under the Apache License, Version 2.0
//
// Lock-free single-producer, single-consumer (SPSC) byte ring buffer for decoupling
// the ViOS socket I/O thread from real-time PipeWire / ALSA audio callbacks.

#pragma once

#include <algorithm>
#include <atomic>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <vector>

namespace neurawin {

class SpscRingBuffer {
public:
    explicit SpscRingBuffer(size_t capacity_pow2 = 262144)
        : capacity_(next_pow2(capacity_pow2)),
          mask_(capacity_ - 1),
          buf_(capacity_, 0) {}

    // Only safe to call when neither producer nor consumer is accessing the ring.
    void reset() {
        read_pos_.store(0, std::memory_order_release);
        write_pos_.store(0, std::memory_order_release);
    }

    size_t capacity() const { return capacity_; }

    size_t write_pos() const {
        return write_pos_.load(std::memory_order_acquire);
    }

    size_t available_read() const {
        const size_t w = write_pos_.load(std::memory_order_acquire);
        const size_t r = read_pos_.load(std::memory_order_relaxed);
        const size_t used = w - r;
        return (used <= capacity_) ? used : 0;
    }

    size_t available_write() const {
        const size_t w = write_pos_.load(std::memory_order_relaxed);
        const size_t r = read_pos_.load(std::memory_order_acquire);
        const size_t used = w - r;
        return (used <= capacity_) ? (capacity_ - used) : 0;
    }

    // Consumer-only O(1) skip (never modifies write_pos_).
    size_t skip(size_t len) {
        const size_t avail = available_read();
        const size_t to_skip = std::min(len, avail);
        if (to_skip == 0) return 0;
        const size_t r = read_pos_.load(std::memory_order_relaxed);
        read_pos_.store(r + to_skip, std::memory_order_release);
        return to_skip;
    }

    // Consumer-only lock-free flush up to a previously snapshotted write_pos().
    // Discards stale data written before target_pos while preserving newer frames.
    void advance_read_to(size_t target_pos) {
        const size_t r = read_pos_.load(std::memory_order_relaxed);
        const size_t w = write_pos_.load(std::memory_order_acquire);
        const size_t dist_to_w = w - r;
        if (dist_to_w > capacity_) return;
        const size_t dist_to_target = target_pos - r;
        if (dist_to_target <= dist_to_w) {
            read_pos_.store(target_pos, std::memory_order_release);
        }
    }

    size_t write(const uint8_t* src, size_t len) {
        const size_t avail = available_write();
        const size_t to_write = std::min(len, avail);
        if (to_write == 0) return 0;

        const size_t w = write_pos_.load(std::memory_order_relaxed);
        const size_t offset = w & mask_;
        const size_t first = std::min(to_write, capacity_ - offset);
        std::memcpy(buf_.data() + offset, src, first);
        if (to_write > first) {
            std::memcpy(buf_.data(), src + first, to_write - first);
        }
        write_pos_.store(w + to_write, std::memory_order_release);
        return to_write;
    }

    size_t read(uint8_t* dst, size_t len) {
        const size_t avail = available_read();
        const size_t to_read = std::min(len, avail);
        if (to_read == 0) return 0;

        const size_t r = read_pos_.load(std::memory_order_relaxed);
        const size_t offset = r & mask_;
        const size_t first = std::min(to_read, capacity_ - offset);
        std::memcpy(dst, buf_.data() + offset, first);
        if (to_read > first) {
            std::memcpy(dst + first, buf_.data(), to_read - first);
        }
        read_pos_.store(r + to_read, std::memory_order_release);
        return to_read;
    }

private:
    static size_t next_pow2(size_t n) {
        size_t p = 1;
        while (p < n) p <<= 1;
        return p;
    }

    size_t capacity_;
    size_t mask_;
    std::vector<uint8_t> buf_;
    alignas(64) std::atomic<size_t> write_pos_{0};
    alignas(64) std::atomic<size_t> read_pos_{0};
};

}  // namespace neurawin
