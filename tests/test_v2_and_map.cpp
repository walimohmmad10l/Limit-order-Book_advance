#include "lob/v2_flat_book.hpp"

#include <cstdlib>
#include <iostream>
#include <vector>

namespace {

using namespace lob;

int g_failures = 0;

#define EXPECT_EQ(actual, expected)                                                      \
    do {                                                                                 \
        const auto a_val = (actual);                                                     \
        const auto e_val = (expected);                                                   \
        if (a_val != e_val) {                                                            \
            std::cerr << "[FAIL] " << __FILE__ << ":" << __LINE__ << " " #actual        \
                      << " != " #expected << "\n";                                       \
            ++g_failures;                                                                \
        }                                                                                \
    } while (0)

#define EXPECT_TRUE(cond)                                                                \
    do {                                                                                 \
        if (!(cond)) {                                                                   \
            std::cerr << "[FAIL] " << __FILE__ << ":" << __LINE__ << " !(" #cond ")\n";  \
            ++g_failures;                                                                \
        }                                                                                \
    } while (0)

OrderRequest make_limit(
    OrderId id,
    Side side,
    Price price,
    Qty qty,
    TraderId trader = 1,
    StpPolicy stp = StpPolicy::None,
    Qty display_qty = 0) {
    return OrderRequest{
        .order_id = id,
        .trader_id = trader,
        .price = price,
        .qty = qty,
        .display_qty = display_qty,
        .side = side,
        .type = OrderType::Limit,
        .stp = stp,
        .timestamp = id,
    };
}

void test_flat_order_id_map_backward_shift() {
    FlatOrderIdMap map(128);
    // Insert keys that deliberately wrap and collide, then delete selectively.
    for (OrderId k = 1; k <= 150; ++k) {
        EXPECT_TRUE(map.insert(k * 97ULL, static_cast<uint32_t>(k)));
    }
    EXPECT_EQ(map.size(), 150U);

    // Erase even multiples, verify odd multiples stay reachable.
    for (OrderId k = 2; k <= 150; k += 2) {
        EXPECT_TRUE(map.erase(k * 97ULL));
    }
    EXPECT_EQ(map.size(), 75U);

    for (OrderId k = 1; k <= 150; ++k) {
        const uint32_t v = map.find(k * 97ULL);
        if (k % 2 == 0) {
            EXPECT_EQ(v, NULL_IDX);
        } else {
            EXPECT_EQ(v, static_cast<uint32_t>(k));
        }
    }

    // Re-insert and erase all.
    for (OrderId k = 2; k <= 150; k += 2) {
        EXPECT_TRUE(map.insert(k * 97ULL, static_cast<uint32_t>(k + 1000)));
    }
    for (OrderId k = 1; k <= 150; ++k) {
        EXPECT_TRUE(map.erase(k * 97ULL));
    }
    EXPECT_EQ(map.size(), 0U);
}

void test_v2_pool_exhaustion_and_price_bounds() {
    V2FlatOrderBook book(V2Config{.min_price = 100, .max_price = 200, .max_orders = 2});
    VectorTradeSink sink;

    EXPECT_EQ(book.submit_order(make_limit(1, Side::Buy, 99, 10), sink).reason, RejectReason::PriceOutOfRange);
    EXPECT_EQ(book.submit_order(make_limit(2, Side::Sell, 201, 10), sink).reason, RejectReason::PriceOutOfRange);

    EXPECT_EQ(book.submit_order(make_limit(3, Side::Buy, 100, 10), sink).status, AckStatus::Accepted);
    EXPECT_EQ(book.submit_order(make_limit(4, Side::Buy, 101, 10), sink).status, AckStatus::Accepted);

    // Modify out-of-range must NOT cancel existing order 3.
    auto bad_mod = book.modify_order(ModifyRequest{3, 250, 10, 5}, sink);
    EXPECT_EQ(bad_mod.status, AckStatus::Rejected);
    EXPECT_EQ(bad_mod.reason, RejectReason::PriceOutOfRange);
    EXPECT_EQ(book.active_order_count(), 2U);

    // Pool is full (2/2) -> next resting order rejects cleanly.
    auto full_rej = book.submit_order(make_limit(5, Side::Buy, 102, 10), sink);
    EXPECT_EQ(full_rej.status, AckStatus::Rejected);
    EXPECT_EQ(full_rej.reason, RejectReason::PoolExhausted);

    // Cancelling frees slot for reuse.
    EXPECT_EQ(book.cancel_order(3).status, AckStatus::Cancelled);
    EXPECT_EQ(book.submit_order(make_limit(5, Side::Buy, 102, 10), sink).status, AckStatus::Accepted);
    EXPECT_EQ(book.active_order_count(), 2U);
}

void test_v2_core_semantics() {
    V2FlatOrderBook book(V2Config{.min_price = 1, .max_price = 1000, .max_orders = 1024});
    VectorTradeSink sink;

    // Iceberg + FIFO + STP + Modify combined sanity check.
    book.submit_order(make_limit(1, Side::Sell, 100, 25, 1, StpPolicy::None, 10), sink);
    book.submit_order(make_limit(2, Side::Sell, 100, 5, 2), sink);

    auto ack = book.submit_order(make_limit(3, Side::Buy, 100, 12, 3), sink);
    EXPECT_EQ(ack.status, AckStatus::Filled);
    EXPECT_EQ(sink.trades.size(), 2U);
    EXPECT_EQ(sink.trades[0].maker_id, 1ULL);
    EXPECT_EQ(sink.trades[0].qty, 10U);
    EXPECT_EQ(sink.trades[1].maker_id, 2ULL);
    EXPECT_EQ(sink.trades[1].qty, 2U);

    // Modify order 2 down to 2 (preserves priority ahead of replenished iceberg order 1).
    EXPECT_EQ(book.modify_order(ModifyRequest{2, 100, 2, 10}, sink).status, AckStatus::Modified);

    sink.clear();
    book.submit_order(make_limit(4, Side::Buy, 100, 5, 3), sink);
    EXPECT_EQ(sink.trades.size(), 2U);
    EXPECT_EQ(sink.trades[0].maker_id, 2ULL);
    EXPECT_EQ(sink.trades[0].qty, 2U);
    EXPECT_EQ(sink.trades[1].maker_id, 1ULL);
    EXPECT_EQ(sink.trades[1].qty, 3U);
    EXPECT_EQ(book.top_of_book().best_ask_qty, 7ULL);
}

} // namespace

int main() {
    test_flat_order_id_map_backward_shift();
    test_v2_pool_exhaustion_and_price_bounds();
    test_v2_core_semantics();

    if (g_failures == 0) {
        std::cout << "[PASS] All V2 flat engine & map unit tests passed.\n";
        return EXIT_SUCCESS;
    }
    std::cerr << "[FAIL] " << g_failures << " assertion(s) failed.\n";
    return EXIT_FAILURE;
}

