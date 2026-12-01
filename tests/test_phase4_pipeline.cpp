#include "lob/itch5.hpp"
#include "lob/journal.hpp"
#include "lob/spsc_ring_buffer.hpp"
#include "lob/thread_pipeline.hpp"
#include "lob/v1_stl_book.hpp"
#include "lob/v3_bitmap_book.hpp"

#include <cstdint>
#include <cstdlib>
#include <filesystem>
#include <iostream>
#include <random>
#include <thread>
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

void test_spsc_multithreaded_stress() {
    SpscRingBuffer<uint64_t> ring(4096);

    // Single-threaded empty/full check
    uint64_t dummy = 0;
    EXPECT_TRUE(!ring.try_pop(dummy));
    for (uint64_t i = 0; i < ring.capacity(); ++i) {
        EXPECT_TRUE(ring.try_push(i));
    }
    EXPECT_TRUE(!ring.try_push(999999));
    for (uint64_t i = 0; i < ring.capacity(); ++i) {
        EXPECT_TRUE(ring.try_pop(dummy));
        EXPECT_EQ(dummy, i);
    }
    EXPECT_TRUE(!ring.try_pop(dummy));

    // Multi-threaded 1M item FIFO transfer
    constexpr uint64_t COUNT = 1'000'000;
    uint64_t checksum = 0;
    bool order_ok = true;

    std::thread consumer([&]() {
        uint64_t expected = 1;
        uint64_t val = 0;
        while (expected <= COUNT) {
            if (ring.try_pop(val)) {
                if (val != expected) {
                    order_ok = false;
                    break;
                }
                checksum += val;
                ++expected;
            }
        }
    });

    std::thread producer([&]() {
        for (uint64_t i = 1; i <= COUNT; ++i) {
            while (!ring.try_push(i)) {
            }
        }
    });

    producer.join();
    consumer.join();

    EXPECT_TRUE(order_ok);
    EXPECT_EQ(checksum, COUNT * (COUNT + 1ULL) / 2ULL);
}

void test_itch5_codec_and_spsc_replay() {
    std::vector<uint8_t> stream;
    // Build a realistic binary ITCH 5.0 sequence:
    // Add Ask #1 (100 @ 100.50), Add Ask #2 (50 @ 100.50), Add Bid #3 (40 @ 100.25),
    // Partial Cancel #1 (-20), Execute #1 (30), Replace #2 -> #4 (60 @ 100.40), Delete #3.
    itch5::ItchEncoder::append_add(stream, 1, 1000, 1, Side::Sell, 100, "AAPL", 1005000);
    itch5::ItchEncoder::append_add(stream, 1, 2000, 2, Side::Sell, 50, "AAPL", 1005000);
    itch5::ItchEncoder::append_add(stream, 1, 3000, 3, Side::Buy, 40, "AAPL", 1002500);
    itch5::ItchEncoder::append_cancel(stream, 1, 4000, 1, 20);
    itch5::ItchEncoder::append_executed(stream, 1, 5000, 1, 30, 777);
    itch5::ItchEncoder::append_replace(stream, 1, 6000, 2, 4, 60, 1004000);
    itch5::ItchEncoder::append_delete(stream, 1, 7000, 3);

    // Reference direct execution on V1
    V1StlOrderBook v1_ref;
    VectorTradeSink ref_sink;
    itch5::ItchBookAdapter ref_adapter(100); // 1005000 -> 10050 ticks
    const std::size_t parsed_ref = itch5::parse_framed_stream(stream, [&](const itch5::DecodedItchMsg& msg) {
        ref_adapter.translate(
            msg,
            [&](const OrderRequest& r) { v1_ref.submit_order(r, ref_sink); },
            [&](OrderId id) { v1_ref.cancel_order(id); },
            [&](const ModifyRequest& m) { v1_ref.modify_order(m, ref_sink); });
    });
    EXPECT_EQ(parsed_ref, 7U);

    // SPSC decoupled execution on V3
    V3BitmapOrderBook v3_spsc(V3Config{9'000, 11'000, 10'000});
    VectorTradeSink spsc_sink;
    SpscRingBuffer<EngineCommand> ring(1024);
    itch5::ItchBookAdapter spsc_adapter(100);

    const PipelineResult res = run_spsc_pipeline(
        ring,
        v3_spsc,
        spsc_sink,
        [&](SpscRingBuffer<EngineCommand>& r) {
            itch5::parse_framed_stream(stream, [&](const itch5::DecodedItchMsg& msg) {
                spsc_adapter.translate(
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
        /*consumer_core=*/0,
        /*producer_core=*/1,
        /*expected_samples=*/64);

    EXPECT_EQ(res.ops_processed, 8U); // Replace generates Cancel + Submit => 8 commands total
    EXPECT_EQ(res.final_state_hash, v1_ref.state_hash());
    EXPECT_EQ(spsc_sink.trades.size(), ref_sink.trades.size());
    EXPECT_EQ(v3_spsc.top_of_book().best_ask, 10040);
    EXPECT_EQ(v3_spsc.top_of_book().best_ask_qty, 60ULL);
    EXPECT_EQ(v3_spsc.top_of_book().best_bid, INVALID_PRICE);
    EXPECT_TRUE(!res.e2e_tsc_samples.empty());
}

void test_binary_journal_deterministic_recovery() {
    const std::filesystem::path journal_path = "build/test_phase4.journal";
    V3BitmapOrderBook live(V3Config{9'000, 11'000, 50'000});
    NullTradeSink live_sink;

    std::mt19937_64 rng(991122ULL);
    std::vector<OrderId> active_ids;
    OrderId next_id = 1;

    {
        BinaryJournalWriter writer(journal_path);
        for (std::size_t i = 0; i < 10'000; ++i) {
            EngineCommand cmd{};
            if ((i % 5 == 0) && !active_ids.empty()) {
                const std::size_t idx = rng() % active_ids.size();
                cmd = EngineCommand::make_cancel(active_ids[idx]);
                active_ids[idx] = active_ids.back();
                active_ids.pop_back();
            } else if ((i % 7 == 0) && !active_ids.empty()) {
                const std::size_t idx = rng() % active_ids.size();
                cmd = EngineCommand::make_modify(ModifyRequest{
                    .order_id = active_ids[idx],
                    .new_price = static_cast<Price>(9'950 + (rng() % 100)),
                    .new_qty = static_cast<Qty>(1 + (rng() % 30)),
                    .timestamp = i + 1,
                });
            } else {
                const OrderId id = next_id++;
                const OrderRequest req{
                    .order_id = id,
                    .trader_id = static_cast<TraderId>(1 + (rng() % 5)),
                    .price = static_cast<Price>(9'950 + (rng() % 100)),
                    .qty = static_cast<Qty>(1 + (rng() % 40)),
                    .display_qty = 0,
                    .side = (rng() % 2 == 0) ? Side::Buy : Side::Sell,
                    .type = OrderType::Limit,
                    .stp = StpPolicy::CancelOldest,
                    .timestamp = i + 1,
                };
                cmd = EngineCommand::make_submit(req);
                active_ids.push_back(id);
            }
            writer.append(cmd);
            execute_command(live, cmd, live_sink);
        }
    }

    V3BitmapOrderBook recovered(V3Config{9'000, 11'000, 50'000});
    NullTradeSink rec_sink;
    const std::size_t replayed = replay_journal(journal_path, recovered, rec_sink);

    EXPECT_EQ(replayed, 10'000U);
    EXPECT_EQ(recovered.state_hash(), live.state_hash());
    EXPECT_EQ(recovered.next_trade_seq(), live.next_trade_seq());
    EXPECT_EQ(recovered.active_order_count(), live.active_order_count());

    std::error_code ec;
    std::filesystem::remove(journal_path, ec);
}

} // namespace

int main() {
    test_spsc_multithreaded_stress();
    test_itch5_codec_and_spsc_replay();
    test_binary_journal_deterministic_recovery();

    if (g_failures == 0) {
        std::cout << "[PASS] All Phase 4 SPSC, ITCH 5.0, and journal recovery tests passed.\n";
        return EXIT_SUCCESS;
    }
    std::cerr << "[FAIL] " << g_failures << " assertion(s) failed.\n";
    return EXIT_FAILURE;
}

