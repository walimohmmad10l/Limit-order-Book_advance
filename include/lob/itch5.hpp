#pragma once

#include "lob/types.hpp"

#include <array>
#include <cstdint>
#include <cstring>
#include <span>
#include <string_view>
#include <unordered_map>
#include <vector>

namespace lob::itch5 {

enum class MsgType : uint8_t {
    Unknown = 0,
    AddOrder = 'A',
    AddOrderMpid = 'F',
    OrderExecuted = 'E',
    OrderCancel = 'X',
    OrderDelete = 'D',
    OrderReplace = 'U',
};

struct DecodedItchMsg {
    MsgType type = MsgType::Unknown;
    uint16_t stock_locate = 0;
    uint64_t timestamp_ns = 0;
    uint64_t order_ref = 0;
    uint64_t new_order_ref = 0;
    uint64_t match_number = 0;
    Side side = Side::Buy;
    uint32_t shares = 0;
    uint32_t price_ticks = 0; // NASDAQ ITCH 5.0 4-decimal fixed point ($0.0001 ticks).
    std::array<char, 8> stock{};
};

inline uint16_t read_be16(const uint8_t* p) noexcept {
    return static_cast<uint16_t>((static_cast<uint16_t>(p[0]) << 8U) |
                                 static_cast<uint16_t>(p[1]));
}

inline uint32_t read_be32(const uint8_t* p) noexcept {
    return (static_cast<uint32_t>(p[0]) << 24U) |
           (static_cast<uint32_t>(p[1]) << 16U) |
           (static_cast<uint32_t>(p[2]) << 8U) |
           static_cast<uint32_t>(p[3]);
}

inline uint64_t read_be48(const uint8_t* p) noexcept {
    return (static_cast<uint64_t>(p[0]) << 40U) |
           (static_cast<uint64_t>(p[1]) << 32U) |
           (static_cast<uint64_t>(p[2]) << 24U) |
           (static_cast<uint64_t>(p[3]) << 16U) |
           (static_cast<uint64_t>(p[4]) << 8U) |
           static_cast<uint64_t>(p[5]);
}

inline uint64_t read_be64(const uint8_t* p) noexcept {
    return (static_cast<uint64_t>(p[0]) << 56U) |
           (static_cast<uint64_t>(p[1]) << 48U) |
           (static_cast<uint64_t>(p[2]) << 40U) |
           (static_cast<uint64_t>(p[3]) << 32U) |
           (static_cast<uint64_t>(p[4]) << 24U) |
           (static_cast<uint64_t>(p[5]) << 16U) |
           (static_cast<uint64_t>(p[6]) << 8U) |
           static_cast<uint64_t>(p[7]);
}

inline void write_be16(uint8_t* p, uint16_t v) noexcept {
    p[0] = static_cast<uint8_t>((v >> 8U) & 0xFFU);
    p[1] = static_cast<uint8_t>(v & 0xFFU);
}

inline void write_be32(uint8_t* p, uint32_t v) noexcept {
    p[0] = static_cast<uint8_t>((v >> 24U) & 0xFFU);
    p[1] = static_cast<uint8_t>((v >> 16U) & 0xFFU);
    p[2] = static_cast<uint8_t>((v >> 8U) & 0xFFU);
    p[3] = static_cast<uint8_t>(v & 0xFFU);
}

inline void write_be48(uint8_t* p, uint64_t v) noexcept {
    p[0] = static_cast<uint8_t>((v >> 40U) & 0xFFU);
    p[1] = static_cast<uint8_t>((v >> 32U) & 0xFFU);
    p[2] = static_cast<uint8_t>((v >> 24U) & 0xFFU);
    p[3] = static_cast<uint8_t>((v >> 16U) & 0xFFU);
    p[4] = static_cast<uint8_t>((v >> 8U) & 0xFFU);
    p[5] = static_cast<uint8_t>(v & 0xFFU);
}

inline void write_be64(uint8_t* p, uint64_t v) noexcept {
    p[0] = static_cast<uint8_t>((v >> 56U) & 0xFFU);
    p[1] = static_cast<uint8_t>((v >> 48U) & 0xFFU);
    p[2] = static_cast<uint8_t>((v >> 40U) & 0xFFU);
    p[3] = static_cast<uint8_t>((v >> 32U) & 0xFFU);
    p[4] = static_cast<uint8_t>((v >> 24U) & 0xFFU);
    p[5] = static_cast<uint8_t>((v >> 16U) & 0xFFU);
    p[6] = static_cast<uint8_t>((v >> 8U) & 0xFFU);
    p[7] = static_cast<uint8_t>(v & 0xFFU);
}

/// Zero-copy decoder over a single raw NASDAQ ITCH 5.0 message payload (without the 2B length prefix).
inline bool decode_payload(std::span<const uint8_t> payload, DecodedItchMsg& out) noexcept {
    if (payload.empty()) {
        return false;
    }
    const uint8_t* d = payload.data();
    const char tag = static_cast<char>(d[0]);

    switch (tag) {
    case 'A':
    case 'F': {
        const std::size_t expected = (tag == 'A') ? 36U : 40U;
        if (payload.size() < expected) {
            return false;
        }
        out.type = (tag == 'A') ? MsgType::AddOrder : MsgType::AddOrderMpid;
        out.stock_locate = read_be16(d + 1);
        out.timestamp_ns = read_be48(d + 5);
        out.order_ref = read_be64(d + 11);
        out.side = (d[19] == 'B') ? Side::Buy : Side::Sell;
        out.shares = read_be32(d + 20);
        std::memcpy(out.stock.data(), d + 24, 8);
        out.price_ticks = read_be32(d + 32);
        return true;
    }
    case 'E': {
        if (payload.size() < 31U) {
            return false;
        }
        out.type = MsgType::OrderExecuted;
        out.stock_locate = read_be16(d + 1);
        out.timestamp_ns = read_be48(d + 5);
        out.order_ref = read_be64(d + 11);
        out.shares = read_be32(d + 19);
        out.match_number = read_be64(d + 23);
        return true;
    }
    case 'X': {
        if (payload.size() < 23U) {
            return false;
        }
        out.type = MsgType::OrderCancel;
        out.stock_locate = read_be16(d + 1);
        out.timestamp_ns = read_be48(d + 5);
        out.order_ref = read_be64(d + 11);
        out.shares = read_be32(d + 19);
        return true;
    }
    case 'D': {
        if (payload.size() < 19U) {
            return false;
        }
        out.type = MsgType::OrderDelete;
        out.stock_locate = read_be16(d + 1);
        out.timestamp_ns = read_be48(d + 5);
        out.order_ref = read_be64(d + 11);
        return true;
    }
    case 'U': {
        if (payload.size() < 35U) {
            return false;
        }
        out.type = MsgType::OrderReplace;
        out.stock_locate = read_be16(d + 1);
        out.timestamp_ns = read_be48(d + 5);
        out.order_ref = read_be64(d + 11);
        out.new_order_ref = read_be64(d + 19);
        out.shares = read_be32(d + 27);
        out.price_ticks = read_be32(d + 31);
        return true;
    }
    default:
        out.type = MsgType::Unknown;
        return false;
    }
}

/// Walks a contiguous buffer of 2-byte big-endian length-prefixed ITCH 5.0 records
/// and invokes `fn(const DecodedItchMsg&)` with zero heap allocations.
template <typename Callback>
std::size_t parse_framed_stream(std::span<const uint8_t> stream, Callback&& fn) {
    std::size_t offset = 0;
    std::size_t count = 0;
    DecodedItchMsg msg{};

    while (offset + 2U <= stream.size()) {
        const uint16_t len = read_be16(stream.data() + offset);
        offset += 2U;
        if (offset + len > stream.size()) {
            break;
        }
        if (decode_payload(stream.subspan(offset, len), msg)) {
            fn(msg);
            ++count;
        }
        offset += len;
    }
    return count;
}

/// Helper to encode length-prefixed binary ITCH 5.0 frames for synthetic feeds and testing.
class ItchEncoder {
public:
    static void append_add(
        std::vector<uint8_t>& buf,
        uint16_t locate,
        uint64_t ts_ns,
        uint64_t order_ref,
        Side side,
        uint32_t shares,
        std::string_view symbol,
        uint32_t price_ticks) {
        std::array<uint8_t, 38> frame{};
        write_be16(frame.data(), 36);
        uint8_t* d = frame.data() + 2;
        d[0] = 'A';
        write_be16(d + 1, locate);
        write_be48(d + 5, ts_ns);
        write_be64(d + 11, order_ref);
        d[19] = (side == Side::Buy) ? 'B' : 'S';
        write_be32(d + 20, shares);
        std::memset(d + 24, ' ', 8);
        std::memcpy(d + 24, symbol.data(), std::min<std::size_t>(symbol.size(), 8U));
        write_be32(d + 32, price_ticks);
        buf.insert(buf.end(), frame.begin(), frame.end());
    }

    static void append_executed(
        std::vector<uint8_t>& buf,
        uint16_t locate,
        uint64_t ts_ns,
        uint64_t order_ref,
        uint32_t exec_shares,
        uint64_t match_number) {
        std::array<uint8_t, 33> frame{};
        write_be16(frame.data(), 31);
        uint8_t* d = frame.data() + 2;
        d[0] = 'E';
        write_be16(d + 1, locate);
        write_be48(d + 5, ts_ns);
        write_be64(d + 11, order_ref);
        write_be32(d + 19, exec_shares);
        write_be64(d + 23, match_number);
        buf.insert(buf.end(), frame.begin(), frame.end());
    }

    static void append_cancel(
        std::vector<uint8_t>& buf,
        uint16_t locate,
        uint64_t ts_ns,
        uint64_t order_ref,
        uint32_t cancel_shares) {
        std::array<uint8_t, 25> frame{};
        write_be16(frame.data(), 23);
        uint8_t* d = frame.data() + 2;
        d[0] = 'X';
        write_be16(d + 1, locate);
        write_be48(d + 5, ts_ns);
        write_be64(d + 11, order_ref);
        write_be32(d + 19, cancel_shares);
        buf.insert(buf.end(), frame.begin(), frame.end());
    }

    static void append_delete(
        std::vector<uint8_t>& buf,
        uint16_t locate,
        uint64_t ts_ns,
        uint64_t order_ref) {
        std::array<uint8_t, 21> frame{};
        write_be16(frame.data(), 19);
        uint8_t* d = frame.data() + 2;
        d[0] = 'D';
        write_be16(d + 1, locate);
        write_be48(d + 5, ts_ns);
        write_be64(d + 11, order_ref);
        buf.insert(buf.end(), frame.begin(), frame.end());
    }

    static void append_replace(
        std::vector<uint8_t>& buf,
        uint16_t locate,
        uint64_t ts_ns,
        uint64_t orig_ref,
        uint64_t new_ref,
        uint32_t shares,
        uint32_t price_ticks) {
        std::array<uint8_t, 37> frame{};
        write_be16(frame.data(), 35);
        uint8_t* d = frame.data() + 2;
        d[0] = 'U';
        write_be16(d + 1, locate);
        write_be48(d + 5, ts_ns);
        write_be64(d + 11, orig_ref);
        write_be64(d + 19, new_ref);
        write_be32(d + 27, shares);
        write_be32(d + 31, price_ticks);
        buf.insert(buf.end(), frame.begin(), frame.end());
    }
};

/// Translates ITCH L3 order-by-order feed messages into matching-engine requests
/// (tracking active order price/qty/side so partial cancels 'X', executions 'E', and
/// replaces 'U' convert cleanly to Submit/Modify/Cancel operations).
class ItchBookAdapter {
public:
    explicit ItchBookAdapter(Price tick_divisor = 100) noexcept
        : tick_divisor_(tick_divisor > 0 ? tick_divisor : 1) {}

    template <typename SubmitFn, typename CancelFn, typename ModifyFn>
    void translate(
        const DecodedItchMsg& msg,
        SubmitFn&& emit_submit,
        CancelFn&& emit_cancel,
        ModifyFn&& emit_modify) {
        switch (msg.type) {
        case MsgType::AddOrder:
        case MsgType::AddOrderMpid: {
            const Price p = to_engine_price(msg.price_ticks);
            tracked_[msg.order_ref] = TrackedOrder{p, msg.shares, msg.side};
            emit_submit(OrderRequest{
                .order_id = msg.order_ref,
                .trader_id = 0,
                .price = p,
                .qty = msg.shares,
                .display_qty = 0,
                .side = msg.side,
                .type = OrderType::Limit,
                .stp = StpPolicy::None,
                .timestamp = msg.timestamp_ns,
            });
            break;
        }
        case MsgType::OrderExecuted: {
            auto it = tracked_.find(msg.order_ref);
            if (it == tracked_.end()) {
                break;
            }
            const Price p = it->second.price;
            const Side taker_side = opposite_side(it->second.side);
            if (msg.shares >= it->second.qty) {
                tracked_.erase(it);
            } else {
                it->second.qty -= msg.shares;
            }
            const OrderId synthetic_taker_id = (1ULL << 62U) | next_exec_seq_++;
            emit_submit(OrderRequest{
                .order_id = synthetic_taker_id,
                .trader_id = 0,
                .price = p,
                .qty = msg.shares,
                .display_qty = 0,
                .side = taker_side,
                .type = OrderType::IOC,
                .stp = StpPolicy::None,
                .timestamp = msg.timestamp_ns,
            });
            break;
        }
        case MsgType::OrderCancel: {
            auto it = tracked_.find(msg.order_ref);
            if (it == tracked_.end()) {
                break;
            }
            if (msg.shares >= it->second.qty) {
                tracked_.erase(it);
                emit_cancel(msg.order_ref);
            } else {
                it->second.qty -= msg.shares;
                emit_modify(ModifyRequest{
                    .order_id = msg.order_ref,
                    .new_price = it->second.price,
                    .new_qty = it->second.qty,
                    .timestamp = msg.timestamp_ns,
                });
            }
            break;
        }
        case MsgType::OrderDelete: {
            tracked_.erase(msg.order_ref);
            emit_cancel(msg.order_ref);
            break;
        }
        case MsgType::OrderReplace: {
            auto it = tracked_.find(msg.order_ref);
            if (it == tracked_.end()) {
                break;
            }
            const Side side = it->second.side;
            tracked_.erase(it);
            emit_cancel(msg.order_ref);

            const Price new_p = to_engine_price(msg.price_ticks);
            tracked_[msg.new_order_ref] = TrackedOrder{new_p, msg.shares, side};
            emit_submit(OrderRequest{
                .order_id = msg.new_order_ref,
                .trader_id = 0,
                .price = new_p,
                .qty = msg.shares,
                .display_qty = 0,
                .side = side,
                .type = OrderType::Limit,
                .stp = StpPolicy::None,
                .timestamp = msg.timestamp_ns,
            });
            break;
        }
        default:
            break;
        }
    }

private:
    struct TrackedOrder {
        Price price = 0;
        Qty qty = 0;
        Side side = Side::Buy;
    };

    Price to_engine_price(uint32_t itch_price) const noexcept {
        const Price p = static_cast<Price>(itch_price) / tick_divisor_;
        return p > 0 ? p : 1;
    }

    Price tick_divisor_;
    std::unordered_map<OrderId, TrackedOrder> tracked_;
    uint64_t next_exec_seq_ = 1;
};

} // namespace lob::itch5
