#include "lob/v1_stl_book.hpp"

#include <cstdlib>
#include <iostream>
#include <sstream>
#include <string>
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

void test_validation_and_rejects() {
    V1StlOrderBook book;
    VectorTradeSink sink;

    EXPECT_EQ(book.submit_order(make_limit(0, Side::Buy, 100, 10), sink).reason, RejectReason::InvalidOrderId);
    EXPECT_EQ(book.submit_order(make_limit(1, Side::Buy, 100, 0), sink).reason, RejectReason::InvalidQty);
    EXPECT_EQ(book.submit_order(make_limit(1, Side::Buy, 0, 10), sink).reason, RejectReason::InvalidPrice);
    EXPECT_EQ(book.submit_order(make_limit(1, Side::Buy, -5, 10), sink).reason, RejectReason::InvalidPrice);

    auto ok = book.submit_order(make_limit(1, Side::Buy, 100, 10), sink);
    EXPECT_EQ(ok.status, AckStatus::Accepted);

    auto dup = book.submit_order(make_limit(1, Side::Sell, 105, 10), sink);
    EXPECT_EQ(dup.status, AckStatus::Rejected);
    EXPECT_EQ(dup.reason, RejectReason::DuplicateOrderId);

    auto unk_cancel = book.cancel_order(999);
    EXPECT_EQ(unk_cancel.status, AckStatus::Rejected);
    EXPECT_EQ(unk_cancel.reason, RejectReason::UnknownOrder);
    EXPECT_EQ(book.active_order_count(), 1U);
}

void test_fifo_and_maker_price_execution() {
    V1StlOrderBook book;
    VectorTradeSink sink;

    book.submit_order(make_limit(1, Side::Sell, 100, 10, 1), sink);
    book.submit_order(make_limit(2, Side::Sell, 100, 15, 2), sink);
    book.submit_order(make_limit(3, Side::Sell, 101, 20, 3), sink);

    // Buy at 105 for 30: sweeps 100 (order 1 then 2), then 5 from order 3 at 101.
    OrderRequest buy = make_limit(10, Side::Buy, 105, 30, 4);
    auto ack = book.submit_order(buy, sink);
    EXPECT_EQ(ack.status, AckStatus::Filled);
    EXPECT_EQ(ack.filled_qty, 30U);
    EXPECT_EQ(sink.trades.size(), 3U);

    EXPECT_EQ(sink.trades[0].maker_id, 1ULL);
    EXPECT_EQ(sink.trades[0].price, 100);
    EXPECT_EQ(sink.trades[0].qty, 10U);

    EXPECT_EQ(sink.trades[1].maker_id, 2ULL);
    EXPECT_EQ(sink.trades[1].price, 100);
    EXPECT_EQ(sink.trades[1].qty, 15U);

    EXPECT_EQ(sink.trades[2].maker_id, 3ULL);
    EXPECT_EQ(sink.trades[2].price, 101);
    EXPECT_EQ(sink.trades[2].qty, 5U);

    auto tob = book.top_of_book();
    EXPECT_EQ(tob.best_ask, 101);
    EXPECT_EQ(tob.best_ask_qty, 15ULL);
    EXPECT_EQ(tob.best_bid, INVALID_PRICE);
}

void test_market_ioc_fok_post_only() {
    V1StlOrderBook book;
    VectorTradeSink sink;

    book.submit_order(make_limit(1, Side::Sell, 100, 10, 1), sink);
    book.submit_order(make_limit(2, Side::Sell, 102, 10, 2), sink);

    // PostOnly crossing should reject without mutation.
    const uint64_t hash_before = book.state_hash();
    OrderRequest po_cross = make_limit(3, Side::Buy, 100, 5, 3);
    po_cross.type = OrderType::PostOnly;
    auto po_rej = book.submit_order(po_cross, sink);
    EXPECT_EQ(po_rej.status, AckStatus::Rejected);
    EXPECT_EQ(po_rej.reason, RejectReason::PostOnlyWouldCross);
    EXPECT_EQ(book.state_hash(), hash_before);

    // PostOnly passive rests normally.
    OrderRequest po_ok = make_limit(4, Side::Buy, 99, 5, 3);
    po_ok.type = OrderType::PostOnly;
    EXPECT_EQ(book.submit_order(po_ok, sink).status, AckStatus::Accepted);

    // FOK requiring 25 at limit 102 only sees 20 -> atomic reject.
    const uint64_t hash_before_fok = book.state_hash();
    OrderRequest fok_fail = make_limit(5, Side::Buy, 102, 25, 4);
    fok_fail.type = OrderType::FOK;
    auto fok_rej = book.submit_order(fok_fail, sink);
    EXPECT_EQ(fok_rej.status, AckStatus::Rejected);
    EXPECT_EQ(fok_rej.reason, RejectReason::FokInsufficientLiquidity);
    EXPECT_EQ(book.state_hash(), hash_before_fok);

    // IOC at 101 for 15 fills 10 @ 100 and cancels remaining 5.
    OrderRequest ioc = make_limit(6, Side::Buy, 101, 15, 4);
    ioc.type = OrderType::IOC;
    auto ioc_ack = book.submit_order(ioc, sink);
    EXPECT_EQ(ioc_ack.status, AckStatus::Cancelled);
    EXPECT_EQ(ioc_ack.filled_qty, 10U);
    EXPECT_EQ(ioc_ack.remaining_qty, 0U);
    EXPECT_EQ(book.top_of_book().best_ask, 102);

    // Market buy for 50 fills remaining 10 @ 102 and cancels rest.
    OrderRequest mkt = make_limit(7, Side::Buy, 0, 50, 4);
    mkt.type = OrderType::Market;
    auto mkt_ack = book.submit_order(mkt, sink);
    EXPECT_EQ(mkt_ack.status, AckStatus::Cancelled);
    EXPECT_EQ(mkt_ack.filled_qty, 10U);
    EXPECT_EQ(book.top_of_book().best_ask, INVALID_PRICE);
}

void test_self_trade_prevention() {
    // 1. CancelNewest
    {
        V1StlOrderBook book;
        VectorTradeSink sink;
        book.submit_order(make_limit(1, Side::Sell, 100, 10, /*trader=*/77), sink);
        auto ack = book.submit_order(make_limit(2, Side::Buy, 100, 15, 77, StpPolicy::CancelNewest), sink);
        EXPECT_EQ(ack.status, AckStatus::Cancelled);
        EXPECT_EQ(ack.reason, RejectReason::StpTriggered);
        EXPECT_EQ(sink.trades.size(), 0U);
        EXPECT_EQ(book.top_of_book().best_ask_qty, 10ULL);
    }

    // 2. CancelOldest
    {
        V1StlOrderBook book;
        VectorTradeSink sink;
        book.submit_order(make_limit(1, Side::Sell, 100, 10, /*trader=*/77), sink);
        book.submit_order(make_limit(2, Side::Sell, 100, 8, /*trader=*/88), sink);
        auto ack = book.submit_order(make_limit(3, Side::Buy, 100, 12, 77, StpPolicy::CancelOldest), sink);
        EXPECT_EQ(ack.status, AckStatus::Accepted);
        EXPECT_EQ(ack.stp_cancelled_count, 1U);
        EXPECT_EQ(ack.filled_qty, 8U);
        EXPECT_EQ(ack.remaining_qty, 4U);
        EXPECT_EQ(sink.trades.size(), 1U);
        EXPECT_EQ(sink.trades[0].maker_id, 2ULL);
        EXPECT_EQ(book.top_of_book().best_bid, 100);
        EXPECT_EQ(book.top_of_book().best_bid_qty, 4ULL);
    }

    // 3. DecrementAndCancel
    {
        V1StlOrderBook book;
        VectorTradeSink sink;
        book.submit_order(make_limit(1, Side::Sell, 100, 10, /*trader=*/77), sink);
        auto ack = book.submit_order(make_limit(2, Side::Buy, 100, 6, 77, StpPolicy::DecrementAndCancel), sink);
        EXPECT_EQ(ack.status, AckStatus::Cancelled);
        EXPECT_EQ(ack.reason, RejectReason::StpTriggered);
        EXPECT_EQ(sink.trades.size(), 0U);
        EXPECT_EQ(book.top_of_book().best_ask_qty, 4ULL);
    }

    // 4. FOK + STP CancelOldest skips self-order without cancelling if insufficient other liquidity
    {
        V1StlOrderBook book;
        VectorTradeSink sink;
        book.submit_order(make_limit(1, Side::Sell, 100, 10, /*trader=*/77), sink);
        book.submit_order(make_limit(2, Side::Sell, 100, 5, /*trader=*/88), sink);
        const uint64_t h0 = book.state_hash();

        OrderRequest fok = make_limit(3, Side::Buy, 100, 10, 77, StpPolicy::CancelOldest);
        fok.type = OrderType::FOK;
        auto rej = book.submit_order(fok, sink);
        EXPECT_EQ(rej.status, AckStatus::Rejected);
        EXPECT_EQ(rej.reason, RejectReason::FokInsufficientLiquidity);
        EXPECT_EQ(book.state_hash(), h0);
    }
}

void test_iceberg_replenishment_and_priority_loss() {
    V1StlOrderBook book;
    VectorTradeSink sink;

    // Order 1: Iceberg Sell 25 total, 10 visible @ 100
    book.submit_order(make_limit(1, Side::Sell, 100, 25, 1, StpPolicy::None, /*display=*/10), sink);
    // Order 2: Normal Sell 5 @ 100 behind Order 1
    book.submit_order(make_limit(2, Side::Sell, 100, 5, 2), sink);

    // Public L2 should only expose 10 + 5 = 15 visible at 100
    auto asks = book.l2_asks(5);
    EXPECT_EQ(asks.size(), 1U);
    EXPECT_EQ(asks[0].visible_qty, 15ULL);
    EXPECT_EQ(asks[0].order_count, 2U);

    // Buy 12 @ 100:
    // - Fills 10 from Order 1's visible slice; Order 1 replenishes 10 and moves BEHIND Order 2!
    // - Remaining 2 fills from Order 2 (leaving Order 2 with 3)!
    auto ack = book.submit_order(make_limit(3, Side::Buy, 100, 12, 3), sink);
    EXPECT_EQ(ack.status, AckStatus::Filled);
    EXPECT_EQ(sink.trades.size(), 2U);
    EXPECT_EQ(sink.trades[0].maker_id, 1ULL);
    EXPECT_EQ(sink.trades[0].qty, 10U);
    EXPECT_EQ(sink.trades[1].maker_id, 2ULL);
    EXPECT_EQ(sink.trades[1].qty, 2U);

    // Now Buy 5 @ 100: should finish Order 2 (3) first, then take 2 from Order 1.
    sink.clear();
    book.submit_order(make_limit(4, Side::Buy, 100, 5, 3), sink);
    EXPECT_EQ(sink.trades.size(), 2U);
    EXPECT_EQ(sink.trades[0].maker_id, 2ULL);
    EXPECT_EQ(sink.trades[0].qty, 3U);
    EXPECT_EQ(sink.trades[1].maker_id, 1ULL);
    EXPECT_EQ(sink.trades[1].qty, 2U);
    EXPECT_EQ(book.top_of_book().best_ask_qty, 8ULL);
}

void test_modify_priority_rules() {
    V1StlOrderBook book;
    VectorTradeSink sink;

    book.submit_order(make_limit(1, Side::Buy, 100, 10, 1), sink);
    book.submit_order(make_limit(2, Side::Buy, 100, 10, 2), sink);

    // Qty reduction on order 1 preserves priority ahead of order 2.
    auto mod_down = book.modify_order(ModifyRequest{1, 100, 6, 10}, sink);
    EXPECT_EQ(mod_down.status, AckStatus::Modified);

    // Qty increase on order 1 moves it behind order 2.
    auto mod_up = book.modify_order(ModifyRequest{1, 100, 12, 11}, sink);
    EXPECT_EQ(mod_up.status, AckStatus::Accepted);

    book.submit_order(make_limit(3, Side::Sell, 100, 10, 3), sink);
    EXPECT_EQ(sink.trades.size(), 1U);
    EXPECT_EQ(sink.trades[0].maker_id, 2ULL); // Order 2 executed first!

    // Repricing order 1 up to 105 when ask 4 @ 104 exists should cross!
    book.submit_order(make_limit(4, Side::Sell, 104, 5, 4), sink);
    sink.clear();
    auto mod_cross = book.modify_order(ModifyRequest{1, 105, 12, 12}, sink);
    EXPECT_EQ(mod_cross.status, AckStatus::Accepted);
    EXPECT_EQ(mod_cross.filled_qty, 5U);
    EXPECT_EQ(mod_cross.remaining_qty, 7U);
    EXPECT_EQ(sink.trades[0].price, 104);
}

} // namespace

int main() {
    test_validation_and_rejects();
    test_fifo_and_maker_price_execution();
    test_market_ioc_fok_post_only();
    test_self_trade_prevention();
    test_iceberg_replenishment_and_priority_loss();
    test_modify_priority_rules();

    if (g_failures == 0) {
        std::cout << "[PASS] All V1 STL oracle unit tests passed.\n";
        return EXIT_SUCCESS;
    }
    std::cerr << "[FAIL] " << g_failures << " assertion(s) failed.\n";
    return EXIT_FAILURE;
}

