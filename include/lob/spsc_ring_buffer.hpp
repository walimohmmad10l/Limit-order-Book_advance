#pragma once

#include <atomic>
#include <bit>
#include <cstddef>
#include <new>
#include <stdexcept>
#include <vector>

namespace lob {

/// Cache-line size used to isolate producer and consumer atomic state against false sharing.
inline constexpr std::size_t CACHE_LINE_SIZE = 64;

/// Bounded Lock-Free Single-Producer Single-Consumer (SPSC) Ring Buffer.
/// - Power-of-2 capacity for fast bitwise wraparound (& mask_).
/// - Separate cache-line alignment (alignas(64)) for producer head/tail_cache and consumer tail/head_cache.
/// - Acquire/Release memory ordering with zero locks and zero hot-path allocations.
template <typename T>
class SpscRingBuffer {
public:
    explicit SpscRingBuffer(std::size_t capacity)
        : buffer_(capacity), mask_(capacity - 1U) {
        if (capacity < 2U || !std::has_single_bit(capacity)) {
            throw std::invalid_argument("SpscRingBuffer capacity must be a power of 2 >= 2");
        }
    }

    SpscRingBuffer(const SpscRingBuffer&) = delete;
    SpscRingBuffer& operator=(const SpscRingBuffer&) = delete;

    /// Producer-only: attempts to enqueue item without blocking. Returns false if full.
    bool try_push(const T& item) noexcept {
        const std::size_t head = head_.load(std::memory_order_relaxed);
        const std::size_t next_head = (head + 1U) & mask_;
        if (next_head == tail_cache_) {
            tail_cache_ = tail_.load(std::memory_order_acquire);
            if (next_head == tail_cache_) {
                return false;
            }
        }
        buffer_[head] = item;
        head_.store(next_head, std::memory_order_release);
        return true;
    }

    /// Consumer-only: attempts to dequeue item without blocking. Returns false if empty.
    bool try_pop(T& item) noexcept {
        const std::size_t tail = tail_.load(std::memory_order_relaxed);
        if (tail == head_cache_) {
            head_cache_ = head_.load(std::memory_order_acquire);
            if (tail == head_cache_) {
                return false;
            }
        }
        item = buffer_[tail];
        tail_.store((tail + 1U) & mask_, std::memory_order_release);
        return true;
    }

    /// Approximate count for monitoring (not linearizable across concurrent threads).
    std::size_t approx_size() const noexcept {
        const std::size_t h = head_.load(std::memory_order_acquire);
        const std::size_t t = tail_.load(std::memory_order_acquire);
        return (h - t) & mask_;
    }

    std::size_t capacity() const noexcept { return buffer_.size() - 1U; }

private:
    std::vector<T> buffer_;
    const std::size_t mask_;

    alignas(CACHE_LINE_SIZE) std::atomic<std::size_t> head_{0};
    std::size_t tail_cache_ = 0;

    alignas(CACHE_LINE_SIZE) std::atomic<std::size_t> tail_{0};
    std::size_t head_cache_ = 0;
};

} // namespace lob

