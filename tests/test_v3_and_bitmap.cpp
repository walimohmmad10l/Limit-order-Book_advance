#include "lob/v3_bitmap_book.hpp"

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

void test_price_bitmap_boundaries() {
    constexpr std::size_t NUM_TICKS = 300'000; // Exercises L0, L1, and multiple L2 words.
    PriceBitmap bm(NUM_TICKS);

    EXPECT_EQ(bm.find_next_set(0), static_cast<int64_t>(NUM_TICKS));
    EXPECT_EQ(bm.find_prev_set(static_cast<int64_t>(NUM_TICKS) - 1), -1);
    EXPECT_EQ(bm.find_prev_set(-1), -1);

    const std::vector<std::size_t> ticks = {
        0, 63, 64, 4095, 4096, 4097, 262143, 262144, 299999
    };
    for (std::size_t t : ticks) {
        bm.set(t);
    }

    int64_t cur = bm.find_next_set(0);
    for (std::size_t expected : ticks) {
        EXPECT_EQ(cur, static_cast<int64_t>(expected));
        cur = bm.find_next_set(cur + 1);
    }
    EXPECT_EQ(cur, static_cast<int64_t>(NUM_TICKS));

    cur = bm.find_prev_set(static_cast<int64_t>(NUM_TICKS) - 1);
    for (auto it = ticks.rbegin(); it != ticks.rend(); ++it) {
        EXPECT_EQ(cur, static_cast<int64_t>(*it));
        cur = bm.find_prev_set(cur - 1);
    }
    EXPECT_EQ(cur, -1);

    // Clear middle ticks across L1/L2 boundary and verify bridging works.
    bm.clear(4096);
    bm.clear(262143);
    EXPECT_EQ(bm.find_next_set(4096), 4097);
    EXPECT_EQ(bm.find_prev_set(262143), 4097);
    EXPECT_EQ(bm.find_next_set(4098), 262144);
}

void test_v3_sparse_gaps_and_semantics() {
    V3BitmapOrderBook book(V3Config{.min_price = 1, .max_price = 200'000, .max_orders = 1024});
    VectorTradeSink sink;

    book.submit_order(OrderRequest{1, 1, 10, 5, 0, Side::Buy, OrderType::Limit, StpPolicy::None, 1}, sink);
    book.submit_order(OrderRequest{2, 1, 190'000, 7, 0, Side::Buy, OrderType::Limit, StpPolicy::None, 2}, sink);
    book.submit_order(OrderRequest{3, 2, 195'000, 10, 4, Side::Sell, OrderType::Limit, StpPolicy::None, 3}, sink);
    book.submit_order(OrderRequest{4, 3, 195'000, 3, 0, Side::Sell, OrderType::Limit, StpPolicy::None, 4}, sink);

    auto l2b = book.l2_bids(5);
    EXPECT_EQ(l2b.size(), 2U);
    EXPECT_EQ(l2b[0].price, 190'000);
    EXPECT_EQ(l2b[1].price, 10);

    // Sweep 190'000 bid completely -> best_bid must jump across 189,990 empty ticks to 10.
    auto sell_ack = book.submit_order(
        OrderRequest{5, 9, 100'000, 7, 0, Side::Sell, OrderType::Limit, StpPolicy::None, 5}, sink);
    EXPECT_EQ(sell_ack.status, AckStatus::Filled);
    EXPECT_EQ(book.top_of_book().best_bid, 10);
    EXPECT_EQ(book.top_of_book().best_bid_qty, 5ULL);

    // Hit iceberg order 3 (4 visible, 6 hidden) with Buy 6 @ 195'000: takes 4 from #3, then 2 from #4.
    sink.clear();
    auto buy_ack = book.submit_order(
        OrderRequest{6, 9, 195'000, 6, 0, Side::Buy, OrderType::Limit, StpPolicy::None, 6}, sink);
    EXPECT_EQ(buy_ack.status, AckStatus::Filled);
    EXPECT_EQ(sink.trades.size(), 2U);
    EXPECT_EQ(sink.trades[0].maker_id, 3ULL);
    EXPECT_EQ(sink.trades[0].qty, 4U);
    EXPECT_EQ(sink.trades[1].maker_id, 4ULL);
    EXPECT_EQ(sink.trades[1].qty, 2U);
}

} // namespace

int main() {
    test_price_bitmap_boundaries();
    test_v3_sparse_gaps_and_semantics();

    if (g_failures == 0) {
        std::cout << "[PASS] All V3 bitmap ladder & bit-scan unit tests passed.\n";
        return EXIT_SUCCESS;
    }
    std::cerr << "[FAIL] " << g_failures << " assertion(s) failed.\n";
    return EXIT_FAILURE;
}

