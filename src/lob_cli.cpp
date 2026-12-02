#include "lob/itch5.hpp"
#include "lob/journal.hpp"
#include "lob/nse_tbt.hpp"
#include "lob/spsc_ring_buffer.hpp"
#include "lob/thread_pipeline.hpp"
#include "lob/v1_stl_book.hpp"
#include "lob/v3_bitmap_book.hpp"

#include <algorithm>
#include <cstdint>
#include <iomanip>
#include <iostream>
#include <sstream>
#include <string>
#include <vector>

namespace {

using namespace lob;

const char* ack_status_str(AckStatus s) noexcept {
    switch (s) {
    case AckStatus::Accepted: return "ACCEPTED";
    case AckStatus::Filled: return "FILLED";
    case AckStatus::Cancelled: return "CANCELLED";
    case AckStatus::Rejected: return "REJECTED";
    case AckStatus::Modified: return "MODIFIED";
    }
    return "UNKNOWN";
}

const char* reject_reason_str(RejectReason r) noexcept {
    switch (r) {
    case RejectReason::None: return "None";
    case RejectReason::InvalidOrderId: return "InvalidOrderId";
    case RejectReason::DuplicateOrderId: return "DuplicateOrderId";
    case RejectReason::InvalidPrice: return "InvalidPrice";
    case RejectReason::InvalidQty: return "InvalidQty";
    case RejectReason::UnknownOrder: return "UnknownOrder";
    case RejectReason::PostOnlyWouldCross: return "PostOnlyWouldCross";
    case RejectReason::FokInsufficientLiquidity: return "FokInsufficientLiquidity";
    case RejectReason::StpTriggered: return "StpTriggered";
    case RejectReason::PoolExhausted: return "PoolExhausted";
    case RejectReason::PriceOutOfRange: return "PriceOutOfRange";
    }
    return "Unknown";
}

template <OrderBookEngine Engine>
void print_book(const Engine& book, std::size_t depth = 6) {
    const auto asks = book.l2_asks(depth);
    const auto bids = book.l2_bids(depth);
    const auto tob = book.top_of_book();

    std::cout << "  --- L2 Order Book (active=" << book.active_order_count()
              << ", hash=0x" << std::hex << book.state_hash() << std::dec << ") ---\n";
    std::cout << "  ASKS (Price | VisibleQty | Orders)\n";
    if (asks.empty()) {
        std::cout << "    <empty>\n";
    } else {
        for (auto it = asks.rbegin(); it != asks.rend(); ++it) {
            std::cout << "    " << std::setw(6) << it->price
                      << " | " << std::setw(10) << it->visible_qty
                      << " | " << it->order_count << "\n";
        }
    }

    if (tob.best_bid != INVALID_PRICE && tob.best_ask != INVALID_PRICE) {
        std::cout << "  --- Spread: " << (tob.best_ask - tob.best_bid)
                  << " ticks (Mid: " << std::fixed << std::setprecision(1)
                  << (0.5 * static_cast<double>(tob.best_bid + tob.best_ask)) << std::dec << ") ---\n";
    } else {
        std::cout << "  --- Spread: N/A ---\n";
    }

    std::cout << "  BIDS (Price | VisibleQty | Orders)\n";
    if (bids.empty()) {
        std::cout << "    <empty>\n";
    } else {
        for (const auto& b : bids) {
            std::cout << "    " << std::setw(6) << b.price
                      << " | " << std::setw(10) << b.visible_qty
                      << " | " << b.order_count << "\n";
        }
    }
    std::cout << "\n";
}

void print_events(const OrderAck& ack, const VectorTradeSink& sink) {
    std::cout << "  -> ACK order_id=" << ack.order_id
              << " status=" << ack_status_str(ack.status)
              << " filled=" << ack.filled_qty
              << " rem=" << ack.remaining_qty;
    if (ack.reason != RejectReason::None) {
        std::cout << " reason=" << reject_reason_str(ack.reason);
    }
    if (ack.stp_cancelled_count > 0) {
        std::cout << " stp_cancelled=" << ack.stp_cancelled_count;
    }
    std::cout << "\n";
    for (const auto& t : sink.trades) {
        std::cout << "     TRADE #" << t.seq
                  << " price=" << t.price
                  << " qty=" << t.qty
                  << " maker=" << t.maker_id << "(T" << t.maker_trader << ")"
                  << " taker=" << t.taker_id << "(T" << t.taker_trader << ")\n";
    }
}

void run_guided_demo() {
    std::cout << "=====================================================================\n";
    std::cout << "  C++20 Low-Latency Limit Order Book: Live Guided Walkthrough (--demo)\n";
    std::cout << "=====================================================================\n\n";

    V1StlOrderBook v1_oracle;
    V3BitmapOrderBook v3(V3Config{1, 200'000, 100'000});
    VectorTradeSink sink1;
    VectorTradeSink sink3;

    auto step = [&](const std::string& label, const OrderRequest& req) {
        std::cout << "[STEP] " << label << "\n";
        sink1.clear();
        sink3.clear();
        const OrderAck a1 = v1_oracle.submit_order(req, sink1);
        const OrderAck a3 = v3.submit_order(req, sink3);
        print_events(a3, sink3);
        if (v1_oracle.state_hash() != v3.state_hash() || a1.status != a3.status) {
            std::cout << "  [ALERT] Oracle mismatch!\n";
        }
        print_book(v3);
    };

    step("Trader 1 posts Iceberg Ask: Sell 25 @ 1005 (visible slice=10, hidden=15)",
         OrderRequest{1, 1, 1005, 25, 10, Side::Sell, OrderType::Limit, StpPolicy::None, 1});

    step("Trader 2 posts normal Ask behind #1: Sell 5 @ 1005",
         OrderRequest{2, 2, 1005, 5, 0, Side::Sell, OrderType::Limit, StpPolicy::None, 2});

    step("Trader 3 posts Bid: Buy 20 @ 1000",
         OrderRequest{3, 3, 1000, 20, 0, Side::Buy, OrderType::Limit, StpPolicy::None, 3});

    step("Trader 4 tries PostOnly Buy @ 1005 (crosses spread -> rejected)",
         OrderRequest{4, 4, 1005, 5, 0, Side::Buy, OrderType::PostOnly, StpPolicy::None, 4});

    step("Trader 5 sends aggressive Limit Buy 12 @ 1005 (takes #1 visible=10, #1 replenishes behind #2, then takes 2 from #2)",
         OrderRequest{5, 5, 1005, 12, 0, Side::Buy, OrderType::Limit, StpPolicy::None, 5});

    step("Trader 1 sends Buy 10 @ 1005 with STP=CancelOldest (cancels Trader 1's own resting Iceberg #1, then takes #2's remaining 3 and rests 7)",
         OrderRequest{6, 1, 1005, 10, 0, Side::Buy, OrderType::Limit, StpPolicy::CancelOldest, 6});

    step("Trader 7 tries FOK Sell 10 @ 1000 (best bid is 1005 qty 7 + 1000 qty 20 -> fills 10 total!)",
         OrderRequest{7, 7, 1000, 10, 0, Side::Sell, OrderType::FOK, StpPolicy::None, 7});

    std::cout << "[VERIFICATION] V1 STL Oracle hash == V3 Bitmap hash? "
              << (v1_oracle.state_hash() == v3.state_hash() ? "YES (100% identical)" : "NO")
              << "\n\n";

    std::cout << "[ITCH 5.0 + SPSC PIPELINE] Encoding binary ITCH frames and replaying across 2 threads...\n";
    std::vector<uint8_t> itch_stream;
    itch5::ItchEncoder::append_add(itch_stream, 1, 100, 101, Side::Buy, 50, "NVDA", 1500000);
    itch5::ItchEncoder::append_add(itch_stream, 1, 200, 102, Side::Sell, 30, "NVDA", 1502000);
    itch5::ItchEncoder::append_executed(itch_stream, 1, 300, 102, 10, 1);
    itch5::ItchEncoder::append_replace(itch_stream, 1, 400, 101, 103, 75, 1501000);

    V3BitmapOrderBook itch_book(V3Config{10'000, 20'000, 10'000});
    VectorTradeSink itch_sink;
    SpscRingBuffer<EngineCommand> ring(1024);
    itch5::ItchBookAdapter adapter(100);

    const PipelineResult res = run_spsc_pipeline(
        ring,
        itch_book,
        itch_sink,
        [&](SpscRingBuffer<EngineCommand>& r) {
            itch5::parse_framed_stream(itch_stream, [&](const itch5::DecodedItchMsg& msg) {
                adapter.translate(
                    msg,
                    [&](const OrderRequest& req) {
                        const EngineCommand cmd = EngineCommand::make_submit(req, read_tsc());
                        while (!r.try_push(cmd)) {
                        }
                    },
                    [&](OrderId id) {
                        const EngineCommand cmd = EngineCommand::make_cancel(id, read_tsc());
                        while (!r.try_push(cmd)) {
                        }
                    },
                    [&](const ModifyRequest& mod) {
                        const EngineCommand cmd = EngineCommand::make_modify(mod, read_tsc());
                        while (!r.try_push(cmd)) {
                        }
                    });
            });
        },
        0,
        1,
        16);

    std::cout << "  Processed " << res.ops_processed << " SPSC commands, trades="
              << itch_sink.trades.size() << "\n";
    print_book(itch_book);
}

void run_nse_demo() {
    std::cout << "\n[NSE MTBT + SPSC PIPELINE] Replaying little-endian RELIANCE (token=2885, 1 tick = INR 0.05)...\n";
    constexpr uint32_t RELIANCE = 2885;
    std::vector<uint8_t> mtbt_stream;
    nse_tbt::NseTbtEncoder::append_new_order(mtbt_stream, 1, 1, 100, 1001, RELIANCE, Side::Buy, 295000, 150);
    nse_tbt::NseTbtEncoder::append_new_order(mtbt_stream, 1, 2, 200, 1002, RELIANCE, Side::Buy, 294950, 200);
    nse_tbt::NseTbtEncoder::append_new_order(mtbt_stream, 1, 3, 300, 1003, RELIANCE, Side::Sell, 295100, 120);
    nse_tbt::NseTbtEncoder::append_trade(mtbt_stream, 1, 4, 400, 9999, 1003, RELIANCE, 295100, 45, Side::Buy);
    nse_tbt::NseTbtEncoder::append_modify_order(mtbt_stream, 1, 5, 500, 1001, RELIANCE, Side::Buy, 295000, 100);

    V3BitmapOrderBook nse_book(V3Config{50'000, 70'000, 10'000});
    VectorTradeSink nse_sink;
    SpscRingBuffer<EngineCommand> ring(1024);
    nse_tbt::SeqGapTracker tracker;
    nse_tbt::NseTbtBookAdapter adapter(RELIANCE, 5);

    const PipelineResult res = run_spsc_pipeline(
        ring,
        nse_book,
        nse_sink,
        [&](SpscRingBuffer<EngineCommand>& r) {
            nse_tbt::parse_mtbt_stream(
                mtbt_stream,
                tracker,
                [&](const nse_tbt::DecodedMtbtMsg& msg) {
                    adapter.translate(
                        msg,
                        [&](const OrderRequest& req) {
                            const auto cmd = EngineCommand::make_submit(req, read_tsc());
                            while (!r.try_push(cmd)) {
                            }
                        },
                        [&](OrderId id) {
                            const auto cmd = EngineCommand::make_cancel(id, read_tsc());
                            while (!r.try_push(cmd)) {
                            }
                        },
                        [&](const ModifyRequest& mod) {
                            const auto cmd = EngineCommand::make_modify(mod, read_tsc());
                            while (!r.try_push(cmd)) {
                            }
                        });
                },
                [](uint16_t, uint32_t, uint32_t) {});
        },
        0,
        1,
        16);

    const auto tob = nse_book.top_of_book();
    std::cout << "  Processed " << res.ops_processed << " NSE MTBT commands, trades="
              << nse_sink.trades.size() << ", gaps=" << tracker.gap_count() << "\n";
    std::cout << std::fixed << std::setprecision(2)
              << "  RELIANCE Best Bid: INR " << (static_cast<double>(tob.best_bid * 5) / 100.0)
              << " (" << tob.best_bid_qty << ")"
              << " | Best Ask: INR " << (static_cast<double>(tob.best_ask * 5) / 100.0)
              << " (" << tob.best_ask_qty << ")\n" << std::dec;
    print_book(nse_book);
}

OrderType parse_type(const std::string& s) {
    if (s == "mkt" || s == "market") return OrderType::Market;
    if (s == "ioc") return OrderType::IOC;
    if (s == "fok") return OrderType::FOK;
    if (s == "post" || s == "postonly") return OrderType::PostOnly;
    return OrderType::Limit;
}

void print_help() {
    std::cout << "Commands:\n"
              << "  buy  <price> <qty> [limit|ioc|fok|post|mkt] [trader_id] [display_qty]\n"
              << "  sell <price> <qty> [limit|ioc|fok|post|mkt] [trader_id] [display_qty]\n"
              << "  cancel <order_id>\n"
              << "  modify <order_id> <new_price> <new_qty>\n"
              << "  book [depth]\n"
              << "  tob | hash | demo | help | quit\n\n";
}

void run_interactive() {
    V3BitmapOrderBook book(V3Config{1, 200'000, 100'000});
    VectorTradeSink sink;
    OrderId next_id = 1;

    std::cout << "Interactive V3 Limit Order Book (prices 1..200000). Type 'help' or 'demo'.\n";
    print_help();

    std::string line;
    while (std::cout << "lob> " && std::getline(std::cin, line)) {
        std::istringstream iss(line);
        std::string cmd;
        if (!(iss >> cmd)) {
            continue;
        }
        if (cmd == "quit" || cmd == "exit" || cmd == "q") {
            break;
        }
        if (cmd == "help") {
            print_help();
            continue;
        }
        if (cmd == "demo") {
            run_guided_demo();
            continue;
        }
        if (cmd == "book") {
            std::size_t depth = 8;
            iss >> depth;
            print_book(book, depth);
            continue;
        }
        if (cmd == "tob") {
            const auto t = book.top_of_book();
            std::cout << "  Bid: " << t.best_bid << " (" << t.best_bid_qty << ")"
                      << " | Ask: " << t.best_ask << " (" << t.best_ask_qty << ")\n";
            continue;
        }
        if (cmd == "hash") {
            std::cout << "  state_hash=0x" << std::hex << book.state_hash() << std::dec << "\n";
            continue;
        }
        if (cmd == "buy" || cmd == "sell") {
            Price price = 0;
            Qty qty = 0;
            if (!(iss >> price >> qty)) {
                std::cout << "  Usage: " << cmd << " <price> <qty> [type] [trader] [display_qty]\n";
                continue;
            }
            std::string type_str = "limit";
            TraderId trader = 1;
            Qty display_qty = 0;
            iss >> type_str >> trader >> display_qty;

            sink.clear();
            const OrderRequest req{
                .order_id = next_id++,
                .trader_id = trader,
                .price = price,
                .qty = qty,
                .display_qty = display_qty,
                .side = (cmd == "buy") ? Side::Buy : Side::Sell,
                .type = parse_type(type_str),
                .stp = StpPolicy::CancelOldest,
                .timestamp = next_id,
            };
            const auto ack = book.submit_order(req, sink);
            print_events(ack, sink);
            continue;
        }
        if (cmd == "cancel") {
            OrderId id = 0;
            if (!(iss >> id)) {
                std::cout << "  Usage: cancel <order_id>\n";
                continue;
            }
            sink.clear();
            print_events(book.cancel_order(id), sink);
            continue;
        }
        if (cmd == "modify") {
            OrderId id = 0;
            Price p = 0;
            Qty q = 0;
            if (!(iss >> id >> p >> q)) {
                std::cout << "  Usage: modify <order_id> <new_price> <new_qty>\n";
                continue;
            }
            sink.clear();
            print_events(book.modify_order(ModifyRequest{id, p, q, next_id++}, sink), sink);
            continue;
        }
        std::cout << "  Unknown command '" << cmd << "'. Type 'help'.\n";
    }
}

} // namespace

int main(int argc, char** argv) {
    if (argc > 1 && std::string(argv[1]) == "--demo") {
        run_guided_demo();
        run_nse_demo();
        return 0;
    }
    if (argc > 1 && std::string(argv[1]) == "--nse-demo") {
        run_nse_demo();
        return 0;
    }
    run_interactive();
    return 0;
}

