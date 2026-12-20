#pragma once

#include <algorithm>
#include <atomic>
#include <cstddef>
#include <cstring>
#include <vector>

namespace airwave {

// Lock-free Single-Producer Single-Consumer (SPSC) ring buffer for interleaved float audio.
// Zero allocations, zero locks, safe to use inside real-time audio callbacks.
class SpscRingBuffer {
public:
    explicit SpscRingBuffer(size_t capacity_samples = 48000 * 2)
        : capacity_(next_power_of_two(std::max<size_t>(capacity_samples, 1024))),
          mask_(capacity_ - 1),
          buffer_(capacity_, 0.0f) {}

    size_t capacity() const noexcept { return capacity_; }

    size_t available_read() const noexcept {
        const size_t w = write_idx_.load(std::memory_order_acquire);
        const size_t r = read_idx_.load(std::memory_order_relaxed);
        return w - r;
    }

    size_t available_write() const noexcept {
        const size_t w = write_idx_.load(std::memory_order_relaxed);
        const size_t r = read_idx_.load(std::memory_order_acquire);
        return capacity_ - (w - r);
    }

    // Returns number of samples written (may be < count if full).
    size_t push(const float* src, size_t count) noexcept {
        const size_t w = write_idx_.load(std::memory_order_relaxed);
        const size_t r = read_idx_.load(std::memory_order_acquire);
        const size_t free_space = capacity_ - (w - r);
        const size_t to_write = std::min(count, free_space);
        if (to_write == 0) return 0;

        const size_t start = w & mask_;
        const size_t first = std::min(to_write, capacity_ - start);
        std::memcpy(buffer_.data() + start, src, first * sizeof(float));
        if (to_write > first) {
            std::memcpy(buffer_.data(), src + first, (to_write - first) * sizeof(float));
        }

        write_idx_.store(w + to_write, std::memory_order_release);
        return to_write;
    }

    // Returns number of samples read (may be < count if empty).
    size_t pop(float* dst, size_t count) noexcept {
        const size_t r = read_idx_.load(std::memory_order_relaxed);
        const size_t w = write_idx_.load(std::memory_order_acquire);
        const size_t avail = w - r;
        const size_t to_read = std::min(count, avail);
        if (to_read == 0) return 0;

        const size_t start = r & mask_;
        const size_t first = std::min(to_read, capacity_ - start);
        std::memcpy(dst, buffer_.data() + start, first * sizeof(float));
        if (to_read > first) {
            std::memcpy(dst + first, buffer_.data(), (to_read - first) * sizeof(float));
        }

        read_idx_.store(r + to_read, std::memory_order_release);
        return to_read;
    }

    // Drops up to `count` oldest samples from the consumer side.
    size_t discard(size_t count) noexcept {
        const size_t r = read_idx_.load(std::memory_order_relaxed);
        const size_t w = write_idx_.load(std::memory_order_acquire);
        const size_t to_drop = std::min(count, w - r);
        read_idx_.store(r + to_drop, std::memory_order_release);
        return to_drop;
    }

    // Consumer-side reset; only call when producer is stopped or synchronized.
    void clear() noexcept {
        read_idx_.store(0, std::memory_order_relaxed);
        write_idx_.store(0, std::memory_order_release);
    }

private:
    static size_t next_power_of_two(size_t v) noexcept {
        size_t p = 1;
        while (p < v) p <<= 1;
        return p;
    }

    const size_t capacity_;
    const size_t mask_;
    std::vector<float> buffer_;
    alignas(64) std::atomic<size_t> write_idx_{0};
    alignas(64) std::atomic<size_t> read_idx_{0};
};

} // namespace airwave
