#pragma once

#include <concepts>
#include <cstdint>
#include <vector>

namespace lob {

/// Fixed-point integer price in ticks (e.g., 1 tick = $0.01 or 1e-4).
/// Strictly positive (> 0) for resting/limit orders; 0 denotes no price / empty side.
using Price = int64_t;
using Qty = uint32_t;
using LevelQty = uint64_t;
using OrderId = uint64_t;
using TraderId = uint32_t;
using Timestamp = uint64_t;

inline constexpr Price INVALID_PRICE = 0;
inline constexpr OrderId INVALID_ORDER_ID = 0;

enum class Side : uint8_t {
    Buy = 0,
    Sell = 1,
};

constexpr Side opposite_side(Side s) noexcept {
    return s == Side::Buy ? Side::Sell : Side::Buy;
}

enum class OrderType : uint8_t {
    Limit = 0,     ///< Good-Till-Cancelled: matches aggressively, remainder rests.
    Market = 1,    ///< Sweeps opposite book until filled or book exhausted.
    IOC = 2,       ///< Immediate-or-Cancel: fills immediately, cancels remainder.
    FOK = 3,       ///< Fill-or-Kill: fills completely immediately or rejects atomically.
    PostOnly = 4,  ///< Maker-only: rests if passive, rejects if it would cross.
};

/// Self-Trade Prevention (STP) policy when taker.trader_id == maker.trader_id (!= 0).
enum class StpPolicy : uint8_t {
    None = 0,               ///< Allow self-matching.
    CancelNewest = 1,       ///< Cancel incoming taker remainder; maker rests untouched.
    CancelOldest = 2,       ///< Cancel resting maker order; taker continues matching.
    DecrementAndCancel = 3, ///< Subtract min(taker, maker) from both without trading.
};

enum class AckStatus : uint8_t {
    Accepted = 0,      ///< Order resting on book (or partially filled and resting).
    Filled = 1,        ///< Order completely filled.
    Cancelled = 2,     ///< Order cancelled (explicit cancel, IOC remainder, or STP CancelNewest).
    Rejected = 3,      ///< Order rejected with zero book mutation.
    Modified = 4,      ///< Resting order modified successfully.
};

enum class RejectReason : uint8_t {
    None = 0,
    InvalidOrderId = 1,
    DuplicateOrderId = 2,
    InvalidPrice = 3,
    InvalidQty = 4,
    UnknownOrder = 5,
    PostOnlyWouldCross = 6,
    FokInsufficientLiquidity = 7,
    StpTriggered = 8,
    PoolExhausted = 9,
    PriceOutOfRange = 10,
};

struct OrderRequest {
    OrderId order_id = INVALID_ORDER_ID;
    TraderId trader_id = 0;      ///< 0 disables STP checks for anonymous/system flow.
    Price price = INVALID_PRICE; ///< Ticks; ignored for Market orders.
    Qty qty = 0;                 ///< Total requested quantity.
    Qty display_qty = 0;         ///< 0 => normal full-display order; >0 && < qty => Iceberg.
    Side side = Side::Buy;
    OrderType type = OrderType::Limit;
    StpPolicy stp = StpPolicy::None;
    Timestamp timestamp = 0;
};

struct ModifyRequest {
    OrderId order_id = INVALID_ORDER_ID;
    Price new_price = INVALID_PRICE;
    Qty new_qty = 0;
    Timestamp timestamp = 0;
};

struct Trade {
    uint64_t seq = 0;
    OrderId maker_id = INVALID_ORDER_ID;
    OrderId taker_id = INVALID_ORDER_ID;
    TraderId maker_trader = 0;
    TraderId taker_trader = 0;
    Price price = INVALID_PRICE; ///< Always executes at resting maker's price.
    Qty qty = 0;
    Side taker_side = Side::Buy;
};

struct OrderAck {
    OrderId order_id = INVALID_ORDER_ID;
    AckStatus status = AckStatus::Rejected;
    RejectReason reason = RejectReason::None;
    Qty filled_qty = 0;
    Qty remaining_qty = 0;
    uint32_t stp_cancelled_count = 0;
};

struct L2Level {
    Price price = INVALID_PRICE;
    LevelQty visible_qty = 0;
    uint32_t order_count = 0;
};

struct TopOfBook {
    Price best_bid = INVALID_PRICE;
    LevelQty best_bid_qty = 0;
    Price best_ask = INVALID_PRICE;
    LevelQty best_ask_qty = 0;
};

/// FNV-1a 64-bit incremental hash helper for deterministic L3 book state verification.
inline constexpr uint64_t FNV1A_OFFSET_BASIS = 14695981039346656037ULL;
inline constexpr uint64_t FNV1A_PRIME = 1099511628211ULL;

constexpr uint64_t fnv1a_mix(uint64_t hash, uint64_t value) noexcept {
    for (int i = 0; i < 8; ++i) {
        const uint8_t byte = static_cast<uint8_t>((value >> (i * 8)) & 0xFFU);
        hash ^= byte;
        hash *= FNV1A_PRIME;
    }
    return hash;
}

/// Callback concept for zero-allocation event emission on the matching hot path.
template <typename Sink>
concept ExecutionSink = requires(Sink& s, const Trade& t) {
    { s.on_trade(t) } -> std::same_as<void>;
};

/// Default sink that collects trades into a reusable std::vector (for tests/oracle/research).
struct VectorTradeSink {
    std::vector<Trade> trades;

    void clear() noexcept { trades.clear(); }
    void on_trade(const Trade& t) { trades.push_back(t); }
};

/// No-op sink for pure throughput benchmarks where trade recording is measured separately.
struct NullTradeSink {
    uint64_t trade_count = 0;
    uint64_t last_seq = 0;

    void on_trade(const Trade& t) noexcept {
        ++trade_count;
        last_seq = t.seq;
    }
};

} // namespace lob

