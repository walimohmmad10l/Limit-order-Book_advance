#pragma once

#include <bit>
#include <cstddef>
#include <cstdint>
#include <vector>

namespace lob {

/// 3-level hierarchical 64-bit occupancy bitmap over [0, num_ticks).
///   L0: 1 bit per tick
///   L1: 1 bit per 64 ticks (1 L0 word)
///   L2: 1 bit per 4,096 ticks (1 L1 word)
/// Supports O(1) bit set/clear and hardware-accelerated next/prev active tick lookup
/// via C++20 <bit> intrinsics (std::countr_zero / std::countl_zero).
class PriceBitmap {
public:
    explicit PriceBitmap(std::size_t num_ticks = 0) : num_ticks_(num_ticks) {
        const std::size_t w0 = (num_ticks + 63U) / 64U;
        const std::size_t w1 = (w0 + 63U) / 64U;
        const std::size_t w2 = (w1 + 63U) / 64U;
        l0_.assign(w0, 0ULL);
        l1_.assign(w1, 0ULL);
        l2_.assign(w2, 0ULL);
    }

    void set(std::size_t tick) noexcept {
        const std::size_t w0 = tick >> 6U;
        const uint64_t m0 = 1ULL << (tick & 63U);
        l0_[w0] |= m0;

        const std::size_t w1 = w0 >> 6U;
        const uint64_t m1 = 1ULL << (w0 & 63U);
        l1_[w1] |= m1;

        const std::size_t w2 = w1 >> 6U;
        const uint64_t m2 = 1ULL << (w1 & 63U);
        l2_[w2] |= m2;
    }

    void clear(std::size_t tick) noexcept {
        const std::size_t w0 = tick >> 6U;
        l0_[w0] &= ~(1ULL << (tick & 63U));
        if (l0_[w0] == 0ULL) {
            const std::size_t w1 = w0 >> 6U;
            l1_[w1] &= ~(1ULL << (w0 & 63U));
            if (l1_[w1] == 0ULL) {
                const std::size_t w2 = w1 >> 6U;
                l2_[w2] &= ~(1ULL << (w1 & 63U));
            }
        }
    }

    bool test(std::size_t tick) const noexcept {
        return (l0_[tick >> 6U] & (1ULL << (tick & 63U))) != 0ULL;
    }

    /// Returns lowest set tick >= from_tick, or num_ticks_ if none exist.
    int64_t find_next_set(int64_t from_tick) const noexcept {
        if (from_tick < 0) {
            from_tick = 0;
        }
        if (static_cast<std::size_t>(from_tick) >= num_ticks_) {
            return static_cast<int64_t>(num_ticks_);
        }

        const std::size_t u = static_cast<std::size_t>(from_tick);
        const std::size_t w0 = u >> 6U;
        const unsigned b0 = static_cast<unsigned>(u & 63U);
        const uint64_t mask0 = l0_[w0] & (~0ULL << b0);
        if (mask0 != 0ULL) {
            return static_cast<int64_t>((w0 << 6U) + static_cast<std::size_t>(std::countr_zero(mask0)));
        }

        const std::size_t next_w0 = w0 + 1U;
        if (next_w0 >= l0_.size()) {
            return static_cast<int64_t>(num_ticks_);
        }

        const std::size_t w1 = next_w0 >> 6U;
        const unsigned b1 = static_cast<unsigned>(next_w0 & 63U);
        const uint64_t mask1 = l1_[w1] & (~0ULL << b1);
        if (mask1 != 0ULL) {
            const std::size_t found_w0 = (w1 << 6U) + static_cast<std::size_t>(std::countr_zero(mask1));
            return static_cast<int64_t>((found_w0 << 6U) + static_cast<std::size_t>(std::countr_zero(l0_[found_w0])));
        }

        const std::size_t next_w1 = w1 + 1U;
        if (next_w1 >= l1_.size()) {
            return static_cast<int64_t>(num_ticks_);
        }

        std::size_t w2 = next_w1 >> 6U;
        const unsigned b2 = static_cast<unsigned>(next_w1 & 63U);
        uint64_t mask2 = l2_[w2] & (~0ULL << b2);
        while (mask2 == 0ULL) {
            ++w2;
            if (w2 >= l2_.size()) {
                return static_cast<int64_t>(num_ticks_);
            }
            mask2 = l2_[w2];
        }

        const std::size_t found_w1 = (w2 << 6U) + static_cast<std::size_t>(std::countr_zero(mask2));
        const std::size_t found_w0 = (found_w1 << 6U) + static_cast<std::size_t>(std::countr_zero(l1_[found_w1]));
        return static_cast<int64_t>((found_w0 << 6U) + static_cast<std::size_t>(std::countr_zero(l0_[found_w0])));
    }

    /// Returns highest set tick <= from_tick, or -1 if none exist.
    int64_t find_prev_set(int64_t from_tick) const noexcept {
        if (from_tick < 0 || num_ticks_ == 0) {
            return -1;
        }
        if (static_cast<std::size_t>(from_tick) >= num_ticks_) {
            from_tick = static_cast<int64_t>(num_ticks_ - 1U);
        }

        const std::size_t u = static_cast<std::size_t>(from_tick);
        const std::size_t w0 = u >> 6U;
        const unsigned b0 = static_cast<unsigned>(u & 63U);
        const uint64_t mask0 = l0_[w0] & (~0ULL >> (63U - b0));
        if (mask0 != 0ULL) {
            return static_cast<int64_t>((w0 << 6U) + static_cast<std::size_t>(63 - std::countl_zero(mask0)));
        }

        if (w0 == 0U) {
            return -1;
        }
        const std::size_t prev_w0 = w0 - 1U;
        const std::size_t w1 = prev_w0 >> 6U;
        const unsigned b1 = static_cast<unsigned>(prev_w0 & 63U);
        const uint64_t mask1 = l1_[w1] & (~0ULL >> (63U - b1));
        if (mask1 != 0ULL) {
            const std::size_t found_w0 = (w1 << 6U) + static_cast<std::size_t>(63 - std::countl_zero(mask1));
            return static_cast<int64_t>((found_w0 << 6U) + static_cast<std::size_t>(63 - std::countl_zero(l0_[found_w0])));
        }

        if (w1 == 0U) {
            return -1;
        }
        const std::size_t prev_w1 = w1 - 1U;
        std::size_t w2 = prev_w1 >> 6U;
        const unsigned b2 = static_cast<unsigned>(prev_w1 & 63U);
        uint64_t mask2 = l2_[w2] & (~0ULL >> (63U - b2));
        while (mask2 == 0ULL) {
            if (w2 == 0U) {
                return -1;
            }
            --w2;
            mask2 = l2_[w2];
        }

        const std::size_t found_w1 = (w2 << 6U) + static_cast<std::size_t>(63 - std::countl_zero(mask2));
        const std::size_t found_w0 = (found_w1 << 6U) + static_cast<std::size_t>(63 - std::countl_zero(l1_[found_w1]));
        return static_cast<int64_t>((found_w0 << 6U) + static_cast<std::size_t>(63 - std::countl_zero(l0_[found_w0])));
    }

    std::size_t num_ticks() const noexcept { return num_ticks_; }

private:
    std::size_t num_ticks_ = 0;
    std::vector<uint64_t> l0_;
    std::vector<uint64_t> l1_;
    std::vector<uint64_t> l2_;
};

} // namespace lob

