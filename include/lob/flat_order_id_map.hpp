#pragma once

#include "lob/types.hpp"

#include <cstddef>
#include <cstdint>
#include <limits>
#include <vector>

namespace lob {

inline constexpr uint32_t NULL_IDX = std::numeric_limits<uint32_t>::max();

/// Open-addressed flat hash table mapping OrderId -> uint32_t pool slot index.
/// Uses power-of-2 capacity, SplitMix64 bit-mixing, and tombstone-free backward-shift
/// deletion so probe lengths stay bounded over millions of insert/cancel cycles with
/// zero heap allocations after construction.
class FlatOrderIdMap {
private:
    struct Entry {
        OrderId key = INVALID_ORDER_ID; // 0 == empty slot (OrderId 0 is invalid in domain).
        uint32_t val = NULL_IDX;
    };

public:
    explicit FlatOrderIdMap(std::size_t expected_max_orders) {
        std::size_t cap = 64;
        const std::size_t target = expected_max_orders * 2 + 16;
        while (cap < target) {
            cap <<= 1U;
        }
        table_.resize(cap);
        mask_ = cap - 1;
        max_load_ = (cap * 3) / 4; // <= 75% load factor cap.
    }

    uint32_t find(OrderId key) const noexcept {
        if (key == INVALID_ORDER_ID) {
            return NULL_IDX;
        }
        std::size_t idx = hash_key(key) & mask_;
        while (true) {
            const Entry& e = table_[idx];
            if (e.key == key) {
                return e.val;
            }
            if (e.key == INVALID_ORDER_ID) {
                return NULL_IDX;
            }
            idx = (idx + 1) & mask_;
        }
    }

    bool contains(OrderId key) const noexcept {
        return find(key) != NULL_IDX;
    }

    /// Inserts (key, val). Returns false if key is invalid, already present, or map is full.
    bool insert(OrderId key, uint32_t val) noexcept {
        if (key == INVALID_ORDER_ID || size_ >= max_load_) {
            return false;
        }
        std::size_t idx = hash_key(key) & mask_;
        while (true) {
            Entry& e = table_[idx];
            if (e.key == INVALID_ORDER_ID) {
                e.key = key;
                e.val = val;
                ++size_;
                return true;
            }
            if (e.key == key) {
                return false;
            }
            idx = (idx + 1) & mask_;
        }
    }

    /// Erases key using backward-shift deletion (no tombstones).
    bool erase(OrderId key) noexcept {
        if (key == INVALID_ORDER_ID) {
            return false;
        }
        std::size_t i = hash_key(key) & mask_;
        while (true) {
            if (table_[i].key == key) {
                break;
            }
            if (table_[i].key == INVALID_ORDER_ID) {
                return false;
            }
            i = (i + 1) & mask_;
        }

        std::size_t j = (i + 1) & mask_;
        while (table_[j].key != INVALID_ORDER_ID) {
            const std::size_t home = hash_key(table_[j].key) & mask_;
            const std::size_t dist_home_to_j = (j - home) & mask_;
            const std::size_t dist_i_to_j = (j - i) & mask_;
            if (dist_home_to_j >= dist_i_to_j) {
                table_[i] = table_[j];
                i = j;
            }
            j = (j + 1) & mask_;
        }

        table_[i].key = INVALID_ORDER_ID;
        table_[i].val = NULL_IDX;
        --size_;
        return true;
    }

    std::size_t size() const noexcept { return size_; }
    std::size_t capacity() const noexcept { return table_.size(); }

private:
    static uint64_t hash_key(OrderId k) noexcept {
        k ^= k >> 30U;
        k *= 0xbf58476d1ce4e5b9ULL;
        k ^= k >> 27U;
        k *= 0x94d049bb133111ebULL;
        k ^= k >> 31U;
        return k;
    }

    std::vector<Entry> table_;
    std::size_t mask_ = 0;
    std::size_t max_load_ = 0;
    std::size_t size_ = 0;
};

} // namespace lob

