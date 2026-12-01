#pragma once

#include "lob/types.hpp"

#include <concepts>
#include <cstddef>
#include <cstdint>
#include <vector>

namespace lob {

/// Compile-time interface shared across V1 (STL), V2 (Flat Arena), and V3 (Bitmap Ladder).
/// Using a C++20 concept avoids virtual dispatch overhead on the hot path while letting the
/// differential fuzzer and benchmark harness parameterize cleanly over any engine.
template <typename Engine>
concept OrderBookEngine = requires(
    Engine& engine,
    const Engine& const_engine,
    const OrderRequest& req,
    const ModifyRequest& mod,
    OrderId order_id,
    VectorTradeSink& sink,
    std::size_t depth) {
    { engine.submit_order(req, sink) } -> std::same_as<OrderAck>;
    { engine.cancel_order(order_id) } -> std::same_as<OrderAck>;
    { engine.modify_order(mod, sink) } -> std::same_as<OrderAck>;
    { const_engine.top_of_book() } -> std::same_as<TopOfBook>;
    { const_engine.l2_bids(depth) } -> std::same_as<std::vector<L2Level>>;
    { const_engine.l2_asks(depth) } -> std::same_as<std::vector<L2Level>>;
    { const_engine.active_order_count() } -> std::same_as<std::size_t>;
    { const_engine.state_hash() } -> std::same_as<uint64_t>;
};

} // namespace lob

