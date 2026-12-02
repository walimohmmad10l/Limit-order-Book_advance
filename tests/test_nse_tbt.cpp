#include "lob/nse_tbt.hpp"
#include "lob/spsc_ring_buffer.hpp"
#include "lob/thread_pipeline.hpp"
#include "lob/v1_stl_book.hpp"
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

void test_little_endian_and_seq_gaps() {
    std::vector<uint8_t> pkt;
    // RELIANCE token=2885, price = 295050 paise (INR 2950.50), stream_id=1, seq=1
    nse_tbt::NseTbtEncoder::append_new_order(pkt, 1, 1, 1000, 5001, 2885, Side::Buy, 295050, 100);
    // Verify little-endian StreamHeader msg_len (38 == 0x26, 0x00)
    EXPECT_EQ(pkt[0], 38);
    EXPECT_EQ(pkt[1], 0);
    EXPECT_EQ(pkt[4], 1); // seq_no LSB == 1

    // Add duplicate seq=1 (should be ignored) and seq=3 (gap: expected 2, got 3)
    nse_tbt::NseTbtEncoder::append_new_order(pkt, 1, 1, 1001, 5002, 2885, Side::Buy, 295050, 50);
    nse_tbt::NseTbtEncoder::append_new_order(pkt, 1, 3, 1002, 5003, 2885, Side::Sell, 295100, 75);

    nse_tbt::SeqGapTracker tracker;
    std::vector<uint64_t> decoded_ids;
    std::vector<uint32_t> gaps;

    const auto stats = nse_tbt::parse_mtbt_stream(
        pkt,
        tracker,
        [&](const nse_tbt::DecodedMtbtMsg& m) { decoded_ids.push_back(m.order_id); },
        [&](uint16_t /*stream*/, uint32_t expected, uint32_t got) {
            gaps.push_back(expected);
            gaps.push_back(got);
        });

    EXPECT_EQ(stats.packets_decoded, 2U);
    EXPECT_EQ(stats.duplicates_ignored, 1U);
    EXPECT_EQ(stats.sequence_gaps, 1U);
    EXPECT_EQ(decoded_ids.size(), 2U);
    EXPECT_EQ(decoded_ids[0], 5001ULL);
    EXPECT_EQ(decoded_ids[1], 5003ULL);
    EXPECT_EQ(gaps[0], 2U);
    EXPECT_EQ(gaps[1], 3U);
}

void test_nse_mtbt_spsc_vs_v1_oracle() {
    constexpr uint32_t RELIANCE = 2885;
    constexpr uint32_t TCS = 11536;

    std::vector<uint8_t> stream;
    // INR 0.05 tick size => tick_paise = 5.
    // Buy #1: 100 @ INR 2950.00 (295000 paise -> 59000 ticks)
    // Sell #2: 80 @ INR 2950.50 (295050 paise -> 59010 ticks)
    // Ignore TCS order #99 on same stream
    // Modify #1: qty 100 -> 60 @ INR 2950.00
    // Partial cancel #2: -20 -> 60 left
    // Trade on #2: Buy aggressor hits 25 @ INR 2950.50 -> 35 left on #2
    nse_tbt::NseTbtEncoder::append_new_order(stream, 1, 1, 100, 1, RELIANCE, Side::Buy, 295000, 100);
    nse_tbt::NseTbtEncoder::append_new_order(stream, 1, 2, 200, 2, RELIANCE, Side::Sell, 295050, 80);
    nse_tbt::NseTbtEncoder::append_new_order(stream, 1, 3, 250, 99, TCS, Side::Buy, 390000, 50);
    nse_tbt::NseTbtEncoder::append_modify_order(stream, 1, 4, 300, 1, RELIANCE, Side::Buy, 295000, 60);
    nse_tbt::NseTbtEncoder::append_cancel_order(stream, 1, 5, 400, 2, RELIANCE, Side::Sell, 20);
    nse_tbt::NseTbtEncoder::append_trade(stream, 1, 6, 500, 8888, 2, RELIANCE, 295050, 25, Side::Buy);

    // Direct V1 oracle
    V1StlOrderBook v1;
    VectorTradeSink v1_sink;
    nse_tbt::SeqGapTracker ref_tracker;
    nse_tbt::NseTbtBookAdapter ref_adapter(RELIANCE, /*tick_paise=*/5);
    nse_tbt::parse_mtbt_stream(
        stream,
        ref_tracker,
        [&](const nse_tbt::DecodedMtbtMsg& m) {
            ref_adapter.translate(
                m,
                [&](const OrderRequest& r) { v1.submit_order(r, v1_sink); },
                [&](OrderId id) { v1.cancel_order(id); },
                [&](const ModifyRequest& mod) { v1.modify_order(mod, v1_sink); });
        },
        [](uint16_t, uint32_t, uint32_t) {});

    // SPSC decoupled V3 execution
    V3BitmapOrderBook v3(V3Config{50'000, 70'000, 10'000});
    VectorTradeSink v3_sink;
    SpscRingBuffer<EngineCommand> ring(1024);
    nse_tbt::SeqGapTracker spsc_tracker;
    nse_tbt::NseTbtBookAdapter spsc_adapter(RELIANCE, 5);

    const PipelineResult res = run_spsc_pipeline(
        ring,
        v3,
        v3_sink,
        [&](SpscRingBuffer<EngineCommand>& r) {
            nse_tbt::parse_mtbt_stream(
                stream,
                spsc_tracker,
                [&](const nse_tbt::DecodedMtbtMsg& m) {
                    spsc_adapter.translate(
                        m,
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
        });

    EXPECT_EQ(res.ops_processed, 5U); // TCS filtered out => 5 RELIANCE commands
    EXPECT_EQ(res.final_state_hash, v1.state_hash());
    EXPECT_EQ(v3_sink.trades.size(), 1U);
    EXPECT_EQ(v3.top_of_book().best_bid, 59000);
    EXPECT_EQ(v3.top_of_book().best_bid_qty, 60ULL);
    EXPECT_EQ(v3.top_of_book().best_ask, 59010);
    EXPECT_EQ(v3.top_of_book().best_ask_qty, 35ULL);
}

} // namespace

int main() {
    test_little_endian_and_seq_gaps();
    test_nse_mtbt_spsc_vs_v1_oracle();

    if (g_failures == 0) {
        std::cout << "[PASS] All NSE MTBT little-endian & SPSC replay tests passed.\n";
        return EXIT_SUCCESS;
    }
    std::cerr << "[FAIL] " << g_failures << " assertion(s) failed.\n";
    return EXIT_FAILURE;
}

