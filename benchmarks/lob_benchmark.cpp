#include "lob/journal.hpp"
#include "lob/spsc_ring_buffer.hpp"
#include "lob/thread_pipeline.hpp"
#include "lob/v1_stl_book.hpp"
#include "lob/v2_flat_book.hpp"
#include "lob/v3_bitmap_book.hpp"

#include <algorithm>
#include <chrono>
#include <cstdint>
#include <filesystem>
#include <fstream>
#include <iomanip>
#include <iostream>
#include <random>
#include <string>
#include <vector>

namespace {

using namespace lob;

struct LatencyStats {
    std::string engine;
    std::string workload;
    std::size_t ops = 0;
    double elapsed_ms = 0.0;
    double throughput_mops = 0.0;
    double p50_ns = 0.0;
    double p90_ns = 0.0;
    double p99_ns = 0.0;
    double p999_ns = 0.0;
    double p9999_ns = 0.0;
    double max_ns = 0.0;
    uint64_t trades = 0;
    uint64_t final_hash = 0;
};

double percentile_ns(const std::vector<uint64_t>& sorted_tsc, double pct, double tsc_per_ns) noexcept {
    if (sorted_tsc.empty()) {
        return 0.0;
    }
    const std::size_t idx = std::min<std::size_t>(
        sorted_tsc.size() - 1U,
        static_cast<std::size_t>((pct / 100.0) * static_cast<double>(sorted_tsc.size() - 1U)));
    return static_cast<double>(sorted_tsc[idx]) / tsc_per_ns;
}

std::vector<EngineCommand> generate_workload(
    std::size_t count,
    uint64_t seed,
    Price lo_price,
    Price hi_price) {
    std::mt19937_64 rng(seed);
    std::uniform_int_distribution<int> op_dist(0, 99);
    std::uniform_int_distribution<int> side_dist(0, 1);
    std::uniform_int_distribution<int> type_dist(0, 99);
    std::uniform_int_distribution<Price> price_dist(lo_price, hi_price);
    std::uniform_int_distribution<Qty> qty_dist(1, 50);

    std::vector<EngineCommand> cmds;
    cmds.reserve(count);

    std::vector<OrderId> active_ids;
    active_ids.reserve(100'000);
    OrderId next_id = 1;

    for (std::size_t i = 0; i < count; ++i) {
        const int op = op_dist(rng);
        if (op < 65 || active_ids.empty()) {
            const OrderId id = next_id++;
            const int tr = type_dist(rng);
            OrderType type = OrderType::Limit;
            if (tr >= 94) {
                type = OrderType::Market;
            } else if (tr >= 86) {
                type = OrderType::IOC;
            } else if (tr >= 80) {
                type = OrderType::FOK;
            } else if (tr >= 72) {
                type = OrderType::PostOnly;
            }
            const OrderRequest req{
                .order_id = id,
                .trader_id = static_cast<TraderId>(1 + (rng() % 8)),
                .price = (type == OrderType::Market) ? INVALID_PRICE : price_dist(rng),
                .qty = qty_dist(rng),
                .display_qty = 0,
                .side = (side_dist(rng) == 0) ? Side::Buy : Side::Sell,
                .type = type,
                .stp = StpPolicy::CancelOldest,
                .timestamp = i + 1,
            };
            cmds.push_back(EngineCommand::make_submit(req));
            if (type == OrderType::Limit || type == OrderType::PostOnly) {
                active_ids.push_back(id);
            }
        } else if (op < 88) {
            const std::size_t pick = rng() % active_ids.size();
            cmds.push_back(EngineCommand::make_cancel(active_ids[pick]));
            active_ids[pick] = active_ids.back();
            active_ids.pop_back();
        } else {
            const std::size_t pick = rng() % active_ids.size();
            cmds.push_back(EngineCommand::make_modify(ModifyRequest{
                .order_id = active_ids[pick],
                .new_price = price_dist(rng),
                .new_qty = qty_dist(rng),
                .timestamp = i + 1,
            }));
        }
    }
    return cmds;
}

template <OrderBookEngine Engine>
LatencyStats bench_single_thread(
    const std::string& name,
    const std::string& workload_name,
    Engine& engine,
    const std::vector<EngineCommand>& warmup,
    const std::vector<EngineCommand>& cmds,
    double tsc_per_ns) {
    NullTradeSink sink;
    for (const auto& cmd : warmup) {
        execute_command(engine, cmd, sink);
    }

    const uint64_t trades_before = sink.trade_count;
    std::vector<uint64_t> tsc_deltas(cmds.size());

    const auto wall0 = std::chrono::steady_clock::now();
    for (std::size_t i = 0; i < cmds.size(); ++i) {
        const uint64_t t0 = read_tsc();
        execute_command(engine, cmds[i], sink);
        const uint64_t t1 = read_tsc();
        tsc_deltas[i] = t1 - t0;
    }
    const auto wall1 = std::chrono::steady_clock::now();

    const double elapsed_ms =
        std::chrono::duration<double, std::milli>(wall1 - wall0).count();
    std::sort(tsc_deltas.begin(), tsc_deltas.end());

    return LatencyStats{
        .engine = name,
        .workload = workload_name,
        .ops = cmds.size(),
        .elapsed_ms = elapsed_ms,
        .throughput_mops = (static_cast<double>(cmds.size()) / (elapsed_ms * 1e-3)) / 1e6,
        .p50_ns = percentile_ns(tsc_deltas, 50.0, tsc_per_ns),
        .p90_ns = percentile_ns(tsc_deltas, 90.0, tsc_per_ns),
        .p99_ns = percentile_ns(tsc_deltas, 99.0, tsc_per_ns),
        .p999_ns = percentile_ns(tsc_deltas, 99.9, tsc_per_ns),
        .p9999_ns = percentile_ns(tsc_deltas, 99.99, tsc_per_ns),
        .max_ns = percentile_ns(tsc_deltas, 100.0, tsc_per_ns),
        .trades = sink.trade_count - trades_before,
        .final_hash = engine.state_hash(),
    };
}

/// Coordinated-omission-aware SPSC benchmark:
/// Producer follows a paced target schedule with periodic 512-order bursts.
/// Each command carries its intended `scheduled_tsc` rather than actual push time,
/// capturing both queuing delay and matching latency under burst load.
LatencyStats bench_spsc_coordinated_omission(
    const std::vector<EngineCommand>& cmds,
    double tsc_per_ns) {
    V3BitmapOrderBook engine(V3Config{1, 200'000, 300'000});
    NullTradeSink sink;
    SpscRingBuffer<EngineCommand> ring(65536);

    const uint64_t steady_gap_tsc = static_cast<uint64_t>(250.0 * tsc_per_ns);
    const PipelineResult res = run_spsc_pipeline(
        ring,
        engine,
        sink,
        [&](SpscRingBuffer<EngineCommand>& r) {
            uint64_t scheduled_tsc = read_tsc();
            for (std::size_t i = 0; i < cmds.size(); ++i) {
                const bool in_burst = (i % 4096U) < 512U;
                if (!in_burst) {
                    scheduled_tsc += steady_gap_tsc;
                    while (read_tsc() < scheduled_tsc) {
                    }
                }
                EngineCommand c = cmds[i];
                c.enqueue_tsc = scheduled_tsc;
                while (!r.try_push(c)) {
                }
            }
        },
        /*consumer_core=*/0,
        /*producer_core=*/1,
        /*expected_samples=*/cmds.size());

    auto samples = res.e2e_tsc_samples;
    std::sort(samples.begin(), samples.end());

    return LatencyStats{
        .engine = "V3_SPSC_CO",
        .workload = "burst-e2e",
        .ops = res.ops_processed,
        .elapsed_ms = 0.0,
        .throughput_mops = 0.0,
        .p50_ns = percentile_ns(samples, 50.0, tsc_per_ns),
        .p90_ns = percentile_ns(samples, 90.0, tsc_per_ns),
        .p99_ns = percentile_ns(samples, 99.0, tsc_per_ns),
        .p999_ns = percentile_ns(samples, 99.9, tsc_per_ns),
        .p9999_ns = percentile_ns(samples, 99.99, tsc_per_ns),
        .max_ns = percentile_ns(samples, 100.0, tsc_per_ns),
        .trades = sink.trade_count,
        .final_hash = res.final_state_hash,
    };
}

void print_row(const LatencyStats& s) {
    std::cout << std::left << std::setw(12) << s.engine
              << std::setw(13) << s.workload
              << std::right << std::fixed << std::setprecision(2)
              << std::setw(9) << s.throughput_mops
              << std::setw(9) << s.p50_ns
              << std::setw(9) << s.p99_ns
              << std::setw(10) << s.p999_ns
              << std::setw(11) << s.p9999_ns
              << std::setw(10) << s.trades
              << "  0x" << std::hex << s.final_hash << std::dec << "\n";
}

} // namespace

int main(int argc, char** argv) {
    std::size_t ops = 250'000;
    std::string csv_path = "build/benchmark_results.csv";

    for (int i = 1; i < argc; ++i) {
        std::string arg = argv[i];
        if (arg.rfind("--ops=", 0) == 0) {
            ops = std::stoull(arg.substr(6));
        } else if (arg.rfind("--csv=", 0) == 0) {
            csv_path = arg.substr(6);
        }
    }

    const double tsc_per_ns = calibrate_tsc_ghz(std::chrono::milliseconds(100));
    std::cout << "Calibrated TSC frequency: " << std::fixed << std::setprecision(3)
              << tsc_per_ns << " GHz\n\n";

    // Generate tight-book (200 ticks) and sparse-book (150,000 ticks) workloads.
    const auto tight_all = generate_workload(ops + 20'000, 101ULL, 9'900, 10'100);
    const std::vector<EngineCommand> tight_warm(tight_all.begin(), tight_all.begin() + 20'000);
    const std::vector<EngineCommand> tight_cmds(tight_all.begin() + 20'000, tight_all.end());

    const auto sparse_all = generate_workload(ops + 20'000, 202ULL, 10'000, 160'000);
    const std::vector<EngineCommand> sparse_warm(sparse_all.begin(), sparse_all.begin() + 20'000);
    const std::vector<EngineCommand> sparse_cmds(sparse_all.begin() + 20'000, sparse_all.end());

    std::vector<LatencyStats> results;

    {
        V1StlOrderBook v1;
        results.push_back(bench_single_thread("V1_STL", "tight-200", v1, tight_warm, tight_cmds, tsc_per_ns));
    }
    {
        V2FlatOrderBook v2(V2Config{1, 200'000, 400'000});
        results.push_back(bench_single_thread("V2_Flat", "tight-200", v2, tight_warm, tight_cmds, tsc_per_ns));
    }
    {
        V3BitmapOrderBook v3(V3Config{1, 200'000, 400'000});
        results.push_back(bench_single_thread("V3_Bitmap", "tight-200", v3, tight_warm, tight_cmds, tsc_per_ns));
    }
    {
        V1StlOrderBook v1;
        results.push_back(bench_single_thread("V1_STL", "sparse-150k", v1, sparse_warm, sparse_cmds, tsc_per_ns));
    }
    {
        V2FlatOrderBook v2(V2Config{1, 200'000, 400'000});
        results.push_back(bench_single_thread("V2_Flat", "sparse-150k", v2, sparse_warm, sparse_cmds, tsc_per_ns));
    }
    {
        V3BitmapOrderBook v3(V3Config{1, 200'000, 400'000});
        results.push_back(bench_single_thread("V3_Bitmap", "sparse-150k", v3, sparse_warm, sparse_cmds, tsc_per_ns));
    }

    results.push_back(bench_spsc_coordinated_omission(tight_cmds, tsc_per_ns));

    std::cout << std::left << std::setw(12) << "Engine"
              << std::setw(13) << "Workload"
              << std::right
              << std::setw(9) << "Mops/s"
              << std::setw(9) << "p50(ns)"
              << std::setw(9) << "p99(ns)"
              << std::setw(10) << "p99.9(ns)"
              << std::setw(11) << "p99.99(ns)"
              << std::setw(10) << "Trades"
              << "  StateHash\n";
    std::cout << std::string(102, '-') << "\n";
    for (const auto& r : results) {
        print_row(r);
    }

    std::filesystem::create_directories(std::filesystem::path(csv_path).parent_path());
    std::ofstream csv(csv_path);
    csv << "engine,workload,ops,throughput_mops,p50_ns,p90_ns,p99_ns,p999_ns,p9999_ns,max_ns,trades,state_hash\n";
    for (const auto& r : results) {
        csv << r.engine << "," << r.workload << "," << r.ops << ","
            << r.throughput_mops << "," << r.p50_ns << "," << r.p90_ns << ","
            << r.p99_ns << "," << r.p999_ns << "," << r.p9999_ns << ","
            << r.max_ns << "," << r.trades << ",0x" << std::hex << r.final_hash << std::dec << "\n";
    }
    std::cout << "\nSaved CSV report to " << csv_path << "\n";
    return 0;
}

