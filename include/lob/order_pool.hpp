#pragma once

#include "lob/flat_order_id_map.hpp"
#include "lob/types.hpp"

#include <cstddef>
#include <cstdint>
#include <vector>

namespace lob {

/// Compact resting order node stored contiguously inside OrderPool.
/// Uses 32-bit pool indices instead of 64-bit pointers for intrusive FIFO linking.
struct OrderNode {
    OrderId order_id = INVALID_ORDER_ID;
    Price price = INVALID_PRICE;
    Qty visible_qty = 0;
    Qty hidden_qty = 0;
    Qty display_qty = 0;
    TraderId trader_id = 0;
    uint32_t prev_idx = NULL_IDX;
    uint32_t next_idx = NULL_IDX;
    Side side = Side::Buy;
    StpPolicy stp = StpPolicy::None;
    uint8_t active = 0;
};

static_assert(sizeof(OrderNode) == 48, "OrderNode layout should remain compact (48 bytes)");

/// Intrusive doubly-linked FIFO queue header for a single price level (32 bytes: 2 per cache line).
struct PriceLevel {
    uint32_t head_idx = NULL_IDX;
    uint32_t tail_idx = NULL_IDX;
    LevelQty visible_qty = 0;
    LevelQty total_qty = 0;
    uint32_t order_count = 0;

    bool empty() const noexcept { return order_count == 0; }
};

static_assert(sizeof(PriceLevel) == 32, "PriceLevel should pack 2 per 64-byte cache line");

/// Pre-allocated slab/arena allocator with an O(1) intrusive free-list.
/// Zero syscalls and zero heap allocations on alloc() / free().
class OrderPool {
public:
    explicit OrderPool(std::size_t capacity) : nodes_(capacity) {
        for (std::size_t i = 0; i < capacity; ++i) {
            nodes_[i].next_idx = (i + 1 < capacity) ? static_cast<uint32_t>(i + 1) : NULL_IDX;
            nodes_[i].prev_idx = NULL_IDX;
            nodes_[i].active = 0;
        }
        free_head_ = capacity > 0 ? 0U : NULL_IDX;
    }

    uint32_t alloc() noexcept {
        if (free_head_ == NULL_IDX) {
            return NULL_IDX;
        }
        const uint32_t idx = free_head_;
        OrderNode& node = nodes_[idx];
        free_head_ = node.next_idx;
        node.prev_idx = NULL_IDX;
        node.next_idx = NULL_IDX;
        node.active = 1;
        ++allocated_count_;
        return idx;
    }

    void free(uint32_t idx) noexcept {
        OrderNode& node = nodes_[idx];
        node.active = 0;
        node.order_id = INVALID_ORDER_ID;
        node.prev_idx = NULL_IDX;
        node.next_idx = free_head_;
        free_head_ = idx;
        --allocated_count_;
    }

    OrderNode& operator[](uint32_t idx) noexcept { return nodes_[idx]; }
    const OrderNode& operator[](uint32_t idx) const noexcept { return nodes_[idx]; }

    std::size_t capacity() const noexcept { return nodes_.size(); }
    std::size_t allocated_count() const noexcept { return allocated_count_; }

private:
    std::vector<OrderNode> nodes_;
    uint32_t free_head_ = NULL_IDX;
    std::size_t allocated_count_ = 0;
};

/// Intrusive FIFO doubly-linked list operations over PriceLevel + OrderPool.
inline void level_push_back(OrderPool& pool, PriceLevel& level, uint32_t idx) noexcept {
    OrderNode& node = pool[idx];
    node.prev_idx = level.tail_idx;
    node.next_idx = NULL_IDX;
    if (level.tail_idx != NULL_IDX) {
        pool[level.tail_idx].next_idx = idx;
    } else {
        level.head_idx = idx;
    }
    level.tail_idx = idx;
    level.visible_qty += node.visible_qty;
    level.total_qty += static_cast<LevelQty>(node.visible_qty) + node.hidden_qty;
    ++level.order_count;
}

inline void level_unlink(OrderPool& pool, PriceLevel& level, uint32_t idx) noexcept {
    const OrderNode& node = pool[idx];
    const uint32_t prev = node.prev_idx;
    const uint32_t next = node.next_idx;

    if (prev != NULL_IDX) {
        pool[prev].next_idx = next;
    } else {
        level.head_idx = next;
    }
    if (next != NULL_IDX) {
        pool[next].prev_idx = prev;
    } else {
        level.tail_idx = prev;
    }

    level.visible_qty -= node.visible_qty;
    level.total_qty -= (static_cast<LevelQty>(node.visible_qty) + node.hidden_qty);
    --level.order_count;
}

/// Moves an existing order (whose quantities were already updated or are about to be updated)
/// to the back of its price level FIFO queue (used on Iceberg tip replenishment).
inline void level_move_to_back(OrderPool& pool, PriceLevel& level, uint32_t idx) noexcept {
    if (level.tail_idx == idx) {
        return; // Already at tail (e.g., single order at level).
    }
    OrderNode& node = pool[idx];
    const uint32_t prev = node.prev_idx;
    const uint32_t next = node.next_idx;

    if (prev != NULL_IDX) {
        pool[prev].next_idx = next;
    } else {
        level.head_idx = next;
    }
    if (next != NULL_IDX) {
        pool[next].prev_idx = prev;
    }

    node.prev_idx = level.tail_idx;
    node.next_idx = NULL_IDX;
    pool[level.tail_idx].next_idx = idx;
    level.tail_idx = idx;
}

} // namespace lob

