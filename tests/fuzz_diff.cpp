#include "lob/v1_stl_book.hpp"
#include "lob/v2_flat_book.hpp"
#include "lob/v3_bitmap_book.hpp"

#include <chrono>
#include <cstdlib>
#include <iostream>
#include <random>
#include <string>
#include <vector>

namespace {

using namespace lob;

bool ack_equal(const OrderAck& a, const OrderAck& b) noexcept {
    return a.order_id == b.order_id &&
           a.status == b.status &&
           a.reason == b.reason &&
           a.filled_qty == b.filled_qty &&
           a.remaining_qty == b.remaining_qty &&
           a.stp_cancelled_count == b.stp_cancelled_count;
}

bool trade_equal(const Trade& a, const Trade& b) noexcept {
    return a.seq == b.seq &&
           a.maker_id == b.maker_id &&
           a.taker_id == b.taker_id &&
           a.maker_trader == b.maker_trader &&
           a.taker_trader == b.taker_trader &&
           a.price == b.price &&
           a.qty == b.qty &&
           a.taker_side == b.taker_side;
}

bool tob_equal(const TopOfBook& a, const TopOfBook& b) noexcept {
    return a.best_bid == b.best_bid &&
           a.best_bid_qty == b.best_bid_qty &&
           a.best_ask == b.best_ask &&
           a.best_ask_qty == b.best_ask_qty;
}

bool run_3way_fuzz(std::size_t num_ops, uint64_t seed, Price lo_price, Price hi_price, const char* label) {
    constexpr Price MIN_PRICE = 1;
    constexpr Price MAX_PRICE = 200'000;

    V1StlOrderBook v1;
    V2FlatOrderBook v2(V2Config{MIN_PRICE, MAX_PRICE, 200'000});
    V3BitmapOrderBook v3(V3Config{MIN_PRICE, MAX_PRICE, 200'000});

    VectorTradeSink sink1;
    VectorTradeSink sink2;
    VectorTradeSink sink3;

    std::mt19937_64 rng(seed);
    std::uniform_int_distribution<int> op_dist(0, 99);
    std::uniform_int_distribution<int> side_dist(0, 1);
    std::uniform_int_distribution<int> type_dist(0, 99);
    std::uniform_int_distribution<int> stp_dist(0, 3);
    std::uniform_int_distribution<TraderId> trader_dist(0, 8);
    std::uniform_int_distribution<Price> price_dist(lo_price, hi_price);
    std::uniform_int_distribution<Qty> qty_dist(1, 50);

    std::vector<OrderId> known_ids;
    known_ids.reserve(100'000);
    OrderId next_id = 1;

    const auto t0 = std::chrono::steady_clock::now();

    for (std::size_t step = 0; step < num_ops; ++step) {
        sink1.clear();
        sink2.clear();
        sink3.clear();

        OrderAck ack1{};
        OrderAck ack2{};
        OrderAck ack3{};
        const int op = op_dist(rng);

        if (op < 65 || known_ids.empty()) {
            const OrderId id = next_id++;
            const Side side = side_dist(rng) == 0 ? Side::Buy : Side::Sell;
            const Price price = price_dist(rng);
            const Qty qty = qty_dist(rng);

            const int t_roll = type_dist(rng);
            OrderType type = OrderType::Limit;
            if (t_roll >= 92) {
                type = OrderType::Market;
            } else if (t_roll >= 82) {
                type = OrderType::IOC;
            } else if (t_roll >= 72) {
                type = OrderType::FOK;
            } else if (t_roll >= 60) {
                type = OrderType::PostOnly;
            }

            Qty display_qty = 0;
            if ((type == OrderType::Limit || type == OrderType::PostOnly) && (rng() % 6 == 0) && qty > 3) {
                display_qty = static_cast<Qty>(1 + (rng() % (qty - 1)));
            }

            const OrderRequest req{
                .order_id = id,
                .trader_id = trader_dist(rng),
                .price = (type == OrderType::Market) ? INVALID_PRICE : price,
                .qty = qty,
                .display_qty = display_qty,
                .side = side,
                .type = type,
                .stp = static_cast<StpPolicy>(stp_dist(rng)),
                .timestamp = step + 1,
            };

            ack1 = v1.submit_order(req, sink1);
            ack2 = v2.submit_order(req, sink2);
            ack3 = v3.submit_order(req, sink3);
            if (ack1.status == AckStatus::Accepted) {
                known_ids.push_back(id);
            }
        } else if (op < 85) {
            const std::size_t pick = rng() % known_ids.size();
            const OrderId id = (rng() % 20 == 0) ? (next_id + 1000) : known_ids[pick];
            ack1 = v1.cancel_order(id);
            ack2 = v2.cancel_order(id);
            ack3 = v3.cancel_order(id);
            if (id == known_ids[pick]) {
                known_ids[pick] = known_ids.back();
                known_ids.pop_back();
            }
        } else {
            const std::size_t pick = rng() % known_ids.size();
            const ModifyRequest mod{
                .order_id = known_ids[pick],
                .new_price = price_dist(rng),
                .new_qty = qty_dist(rng),
                .timestamp = step + 1,
            };
            ack1 = v1.modify_order(mod, sink1);
            ack2 = v2.modify_order(mod, sink2);
            ack3 = v3.modify_order(mod, sink3);
        }

        if (!ack_equal(ack1, ack2) || !ack_equal(ack1, ack3)) {
            std::cerr << "[FAIL] Ack mismatch (" << label << ") at step " << step << "\n";
            return false;
        }
        if (sink1.trades.size() != sink2.trades.size() || sink1.trades.size() != sink3.trades.size()) {
            std::cerr << "[FAIL] Trade count mismatch (" << label << ") at step " << step << "\n";
            return false;
        }
        for (std::size_t i = 0; i < sink1.trades.size(); ++i) {
            if (!trade_equal(sink1.trades[i], sink2.trades[i]) ||
                !trade_equal(sink1.trades[i], sink3.trades[i])) {
                std::cerr << "[FAIL] Trade[" << i << "] mismatch (" << label << ") at step " << step << "\n";
                return false;
            }
        }
        if (!tob_equal(v1.top_of_book(), v2.top_of_book()) ||
            !tob_equal(v1.top_of_book(), v3.top_of_book()) ||
            v1.active_order_count() != v2.active_order_count() ||
            v1.active_order_count() != v3.active_order_count()) {
            std::cerr << "[FAIL] TopOfBook / active_order_count mismatch (" << label << ") at step " << step << "\n";
            return false;
        }

        if (step < 15'000 || (step % 200 == 0) || step + 1 == num_ops) {
            const uint64_t h1 = v1.state_hash();
            if (h1 != v2.state_hash() || h1 != v3.state_hash()) {
                std::cerr << "[FAIL] Full L3 state_hash mismatch (" << label << ") at step " << step << "\n";
                return false;
            }
        }
    }

    const auto t1 = std::chrono::steady_clock::now();
    const double secs = std::chrono::duration<double>(t1 - t0).count();

    std::cout << "[PASS] 3-way fuzzing (" << label << ") matched 100% across " << num_ops
              << " ops (seed=" << seed << ", final_active=" << v3.active_order_count()
              << ", trades=" << (v3.next_trade_seq() - 1)
              << ", elapsed=" << secs << "s)\n";
    return true;
}

} // namespace

int main(int argc, char** argv) {
    std::size_t num_ops = 250'000;
    uint64_t seed = 20261201ULL;

    for (int i = 1; i < argc; ++i) {
        std::string arg = argv[i];
        if (arg.rfind("--ops=", 0) == 0) {
            num_ops = std::stoull(arg.substr(6));
        } else if (arg.rfind("--seed=", 0) == 0) {
            seed = std::stoull(arg.substr(7));
        }
    }

    if (!run_3way_fuzz(num_ops, seed, 9'900, 10'100, "tight-200")) {
        return EXIT_FAILURE;
    }
    if (!run_3way_fuzz(num_ops / 2, seed + 1, 1'000, 190'000, "sparse-190k")) {
        return EXIT_FAILURE;
    }
    return EXIT_SUCCESS;
}
