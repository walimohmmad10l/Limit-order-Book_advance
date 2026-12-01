#pragma once

#include "lob/journal.hpp"
#include "lob/order_book_concept.hpp"
#include "lob/spsc_ring_buffer.hpp"
#include "lob/types.hpp"

#include <chrono>
#include <cstddef>
#include <cstdint>
#include <thread>
#include <vector>

#if defined(_WIN32)
#    ifndef NOMINMAX
#        define NOMINMAX
#    endif
#    include <windows.h>
#    include <intrin.h>
#elif defined(__x86_64__) || defined(__i386__)
#    include <pthread.h>
#    include <sched.h>
#    include <x86intrin.h>
#else
#    include <pthread.h>
#    include <sched.h>
#endif

namespace lob {

/// High-resolution hardware cycle counter (for relative latency comparison and queue-to-match deltas).
inline uint64_t read_tsc() noexcept {
#if defined(_WIN32) && (defined(_M_X64) || defined(__x86_64__) || defined(_M_IX86))
    return __rdtsc();
#elif defined(__x86_64__) || defined(__i386__)
    return __rdtsc();
#else
    return static_cast<uint64_t>(
        std::chrono::steady_clock::now().time_since_epoch().count());
#endif
}

/// Calibrates approximate TSC ticks per nanosecond using a brief steady_clock spin.
inline double calibrate_tsc_ghz(std::chrono::milliseconds window = std::chrono::milliseconds(50)) noexcept {
    const auto wall0 = std::chrono::steady_clock::now();
    const uint64_t tsc0 = read_tsc();
    while (std::chrono::steady_clock::now() - wall0 < window) {
        // Busy-wait over calibration window.
    }
    const auto wall1 = std::chrono::steady_clock::now();
    const uint64_t tsc1 = read_tsc();
    const double ns = static_cast<double>(
        std::chrono::duration_cast<std::chrono::nanoseconds>(wall1 - wall0).count());
    return ns > 0.0 ? static_cast<double>(tsc1 - tsc0) / ns : 1.0;
}

/// Pins the calling thread to a specific logical CPU core (best-effort, returns false if unsupported).
inline bool pin_current_thread(int core_id) noexcept {
    if (core_id < 0) {
        return false;
    }
#if defined(_WIN32)
    if (core_id >= 64) {
        return false;
    }
    const DWORD_PTR mask = (DWORD_PTR{1} << static_cast<unsigned>(core_id));
    return SetThreadAffinityMask(GetCurrentThread(), mask) != 0;
#elif defined(__linux__)
    cpu_set_t cpuset;
    CPU_ZERO(&cpuset);
    CPU_SET(core_id, &cpuset);
    return pthread_setaffinity_np(pthread_self(), sizeof(cpu_set_t), &cpuset) == 0;
#else
    (void)core_id;
    return false;
#endif
}

struct PipelineResult {
    std::size_t ops_processed = 0;
    uint64_t final_state_hash = 0;
    std::vector<uint64_t> e2e_tsc_samples;
};

/// Decoupled 2-thread SPSC pipeline:
///   - Producer pushes EngineCommands (with optional enqueue_tsc stamped at arrival)
///   - Consumer thread (optionally core-pinned) spins on SpscRingBuffer and drives Engine
template <OrderBookEngine Engine, ExecutionSink Sink, typename ProducerFn>
inline PipelineResult run_spsc_pipeline(
    SpscRingBuffer<EngineCommand>& ring,
    Engine& engine,
    Sink& sink,
    ProducerFn&& producer_fn,
    int consumer_core = -1,
    int producer_core = -1,
    std::size_t expected_samples = 0) {
    PipelineResult res;
    if (expected_samples > 0) {
        res.e2e_tsc_samples.reserve(expected_samples);
    }

    std::thread consumer([&]() {
        if (consumer_core >= 0) {
            pin_current_thread(consumer_core);
        }
        EngineCommand cmd{};
        while (true) {
            if (!ring.try_pop(cmd)) {
                continue;
            }
            if (cmd.kind == CommandKind::Shutdown) {
                break;
            }
            execute_command(engine, cmd, sink);
            if (expected_samples > 0 && cmd.enqueue_tsc != 0) {
                const uint64_t now_tsc = read_tsc();
                if (res.e2e_tsc_samples.size() < expected_samples) {
                    res.e2e_tsc_samples.push_back(now_tsc - cmd.enqueue_tsc);
                }
            }
            ++res.ops_processed;
        }
        res.final_state_hash = engine.state_hash();
    });

    std::thread producer([&]() {
        if (producer_core >= 0) {
            pin_current_thread(producer_core);
        }
        producer_fn(ring);
        const EngineCommand stop = EngineCommand::make_shutdown();
        while (!ring.try_push(stop)) {
        }
    });

    producer.join();
    consumer.join();
    return res;
}

} // namespace lob

