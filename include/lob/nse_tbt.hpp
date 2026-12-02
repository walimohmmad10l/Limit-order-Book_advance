#pragma once

#include "lob/types.hpp"

#include <algorithm>
#include <array>
#include <cstdint>
#include <cstring>
#include <span>
#include <unordered_map>
#include <vector>

namespace lob::nse_tbt {

enum class MsgType : uint8_t {
    Unknown = 0,
    NewOrder = 'N',
    ModifyOrder = 'M',
    CancelOrder = 'X',
    Trade = 'T',
};

struct StreamHeader {
    uint16_t msg_len = 0;   // Total packet length including 8-byte StreamHeader.
    uint16_t stream_id = 0; // Multicast contract stream ID.
    uint32_t seq_no = 0;    // Monotonically increasing per stream_id (starts at 1).
};

inline constexpr std::size_t STREAM_HEADER_SIZE = 8U;

struct DecodedMtbtMsg {
    StreamHeader header{};
    MsgType type = MsgType::Unknown;
    uint64_t timestamp_ns = 0;
    uint64_t order_id = 0;       // Used by N, M, X (and buy_order_id for T).
    uint64_t sell_order_id = 0;  // Used by T.
    uint32_t token = 0;          // NSE security/contract token.
    Side side = Side::Buy;       // Order side (or aggressor side for T).
    int32_t price_paise = 0;     // Fixed-point integer paise (e.g., 295050 == INR 2950.50).
    uint32_t quantity = 0;
};

inline uint16_t read_le16(const uint8_t* p) noexcept {
    return static_cast<uint16_t>(static_cast<uint16_t>(p[0]) |
                                 (static_cast<uint16_t>(p[1]) << 8U));
}

inline uint32_t read_le32(const uint8_t* p) noexcept {
    return static_cast<uint32_t>(p[0]) |
           (static_cast<uint32_t>(p[1]) << 8U) |
           (static_cast<uint32_t>(p[2]) << 16U) |
           (static_cast<uint32_t>(p[3]) << 24U);
}

inline uint64_t read_le64(const uint8_t* p) noexcept {
    return static_cast<uint64_t>(p[0]) |
           (static_cast<uint64_t>(p[1]) << 8U) |
           (static_cast<uint64_t>(p[2]) << 16U) |
           (static_cast<uint64_t>(p[3]) << 24U) |
           (static_cast<uint64_t>(p[4]) << 32U) |
           (static_cast<uint64_t>(p[5]) << 40U) |
           (static_cast<uint64_t>(p[6]) << 48U) |
           (static_cast<uint64_t>(p[7]) << 56U);
}

inline void write_le16(uint8_t* p, uint16_t v) noexcept {
    p[0] = static_cast<uint8_t>(v & 0xFFU);
    p[1] = static_cast<uint8_t>((v >> 8U) & 0xFFU);
}

inline void write_le32(uint8_t* p, uint32_t v) noexcept {
    p[0] = static_cast<uint8_t>(v & 0xFFU);
    p[1] = static_cast<uint8_t>((v >> 8U) & 0xFFU);
    p[2] = static_cast<uint8_t>((v >> 16U) & 0xFFU);
    p[3] = static_cast<uint8_t>((v >> 24U) & 0xFFU);
}

inline void write_le64(uint8_t* p, uint64_t v) noexcept {
    p[0] = static_cast<uint8_t>(v & 0xFFU);
    p[1] = static_cast<uint8_t>((v >> 8U) & 0xFFU);
    p[2] = static_cast<uint8_t>((v >> 16U) & 0xFFU);
    p[3] = static_cast<uint8_t>((v >> 24U) & 0xFFU);
    p[4] = static_cast<uint8_t>((v >> 32U) & 0xFFU);
    p[5] = static_cast<uint8_t>((v >> 40U) & 0xFFU);
    p[6] = static_cast<uint8_t>((v >> 48U) & 0xFFU);
    p[7] = static_cast<uint8_t>((v >> 56U) & 0xFFU);
}

/// Zero-copy little-endian decoder for a single packed NSE MTBT UDP packet (STREAM_HEADER + STREAM_DATA).
inline bool decode_packet(std::span<const uint8_t> packet, DecodedMtbtMsg& out) noexcept {
    if (packet.size() < STREAM_HEADER_SIZE + 1U) {
        return false;
    }
    const uint8_t* base = packet.data();
    out.header.msg_len = read_le16(base);
    out.header.stream_id = read_le16(base + 2);
    out.header.seq_no = read_le32(base + 4);
    if (out.header.msg_len < STREAM_HEADER_SIZE + 1U || packet.size() < out.header.msg_len) {
        return false;
    }

    const uint8_t* d = base + STREAM_HEADER_SIZE;
    const std::size_t payload_len = static_cast<std::size_t>(out.header.msg_len) - STREAM_HEADER_SIZE;
    const char tag = static_cast<char>(d[0]);

    switch (tag) {
    case 'N':
    case 'M': {
        // [0] cMsgType(1), [1..8] ts(8), [9..16] order_id(8), [17..20] token(4),
        // [21] side(1), [22..25] price_paise(4), [26..29] qty(4) => 30 bytes payload.
        if (payload_len < 30U) {
            return false;
        }
        out.type = (tag == 'N') ? MsgType::NewOrder : MsgType::ModifyOrder;
        out.timestamp_ns = read_le64(d + 1);
        out.order_id = read_le64(d + 9);
        out.sell_order_id = 0;
        out.token = read_le32(d + 17);
        out.side = (d[21] == 'B') ? Side::Buy : Side::Sell;
        out.price_paise = static_cast<int32_t>(read_le32(d + 22));
        out.quantity = read_le32(d + 26);
        return true;
    }
    case 'X': {
        // [0] 'X'(1), [1..8] ts(8), [9..16] order_id(8), [17..20] token(4),
        // [21] side(1), [22..25] cancel_qty(4) => 26 bytes payload.
        if (payload_len < 26U) {
            return false;
        }
        out.type = MsgType::CancelOrder;
        out.timestamp_ns = read_le64(d + 1);
        out.order_id = read_le64(d + 9);
        out.sell_order_id = 0;
        out.token = read_le32(d + 17);
        out.side = (d[21] == 'B') ? Side::Buy : Side::Sell;
        out.price_paise = 0;
        out.quantity = read_le32(d + 22);
        return true;
    }
    case 'T': {
        // [0] 'T'(1), [1..8] ts(8), [9..16] buy_id(8), [17..24] sell_id(8),
        // [25..28] token(4), [29..32] price_paise(4), [33..36] qty(4), [37] aggr(1) => 38 bytes payload.
        if (payload_len < 38U) {
            return false;
        }
        out.type = MsgType::Trade;
        out.timestamp_ns = read_le64(d + 1);
        out.order_id = read_le64(d + 9);
        out.sell_order_id = read_le64(d + 17);
        out.token = read_le32(d + 25);
        out.price_paise = static_cast<int32_t>(read_le32(d + 29));
        out.quantity = read_le32(d + 33);
        out.side = (d[37] == 'B') ? Side::Buy : Side::Sell;
        return true;
    }
    default:
        out.type = MsgType::Unknown;
        return false;
    }
}

/// Tracks per-stream UDP sequence numbers for multicast gap/duplicate detection.
class SeqGapTracker {
public:
    enum class Status : uint8_t {
        InOrder = 0,
        GapDetected = 1,
        DuplicateOrStale = 2,
    };

    struct CheckResult {
        Status status = Status::InOrder;
        uint32_t expected_seq = 1;
        uint32_t received_seq = 0;
    };

    CheckResult check(uint16_t stream_id, uint32_t seq_no) noexcept {
        auto [it, inserted] = next_expected_.emplace(stream_id, 1U);
        const uint32_t expected = it->second;
        if (seq_no == expected) {
            it->second = seq_no + 1U;
            return CheckResult{Status::InOrder, expected, seq_no};
        }
        if (seq_no < expected) {
            return CheckResult{Status::DuplicateOrStale, expected, seq_no};
        }
        // Gap detected: advance expectation past seq_no after reporting gap for TCP recovery.
        it->second = seq_no + 1U;
        return CheckResult{Status::GapDetected, expected, seq_no};
    }

    uint64_t gap_count() const noexcept { return gaps_; }
    uint64_t duplicate_count() const noexcept { return duplicates_; }

    void record(const CheckResult& r) noexcept {
        if (r.status == Status::GapDetected) {
            ++gaps_;
        } else if (r.status == Status::DuplicateOrStale) {
            ++duplicates_;
        }
    }

private:
    std::unordered_map<uint16_t, uint32_t> next_expected_;
    uint64_t gaps_ = 0;
    uint64_t duplicates_ = 0;
};

struct MtbtParseStats {
    std::size_t packets_decoded = 0;
    uint64_t sequence_gaps = 0;
    uint64_t duplicates_ignored = 0;
};

/// Walks a packed buffer of NSE MTBT packets, enforcing per-stream sequence ordering
/// and invoking `on_msg(const DecodedMtbtMsg&)` with zero heap allocations per message.
template <typename MsgCallback, typename GapCallback>
MtbtParseStats parse_mtbt_stream(
    std::span<const uint8_t> stream,
    SeqGapTracker& seq_tracker,
    MsgCallback&& on_msg,
    GapCallback&& on_gap) {
    MtbtParseStats stats{};
    std::size_t offset = 0;
    DecodedMtbtMsg msg{};

    while (offset + STREAM_HEADER_SIZE <= stream.size()) {
        const uint16_t msg_len = read_le16(stream.data() + offset);
        if (msg_len < STREAM_HEADER_SIZE + 1U || offset + msg_len > stream.size()) {
            break;
        }
        if (decode_packet(stream.subspan(offset, msg_len), msg)) {
            const auto seq_res = seq_tracker.check(msg.header.stream_id, msg.header.seq_no);
            seq_tracker.record(seq_res);
            if (seq_res.status == SeqGapTracker::Status::DuplicateOrStale) {
                ++stats.duplicates_ignored;
                offset += msg_len;
                continue;
            }
            if (seq_res.status == SeqGapTracker::Status::GapDetected) {
                ++stats.sequence_gaps;
                on_gap(msg.header.stream_id, seq_res.expected_seq, seq_res.received_seq);
            }
            on_msg(msg);
            ++stats.packets_decoded;
        }
        offset += msg_len;
    }
    return stats;
}

/// Little-endian packet encoder for NSE MTBT synthetic streams and testing.
class NseTbtEncoder {
public:
    static void append_new_order(
        std::vector<uint8_t>& buf,
        uint16_t stream_id,
        uint32_t seq_no,
        uint64_t ts_ns,
        uint64_t order_id,
        uint32_t token,
        Side side,
        int32_t price_paise,
        uint32_t qty) {
        append_order_msg(buf, 'N', stream_id, seq_no, ts_ns, order_id, token, side, price_paise, qty);
    }

    static void append_modify_order(
        std::vector<uint8_t>& buf,
        uint16_t stream_id,
        uint32_t seq_no,
        uint64_t ts_ns,
        uint64_t order_id,
        uint32_t token,
        Side side,
        int32_t new_price_paise,
        uint32_t new_qty) {
        append_order_msg(buf, 'M', stream_id, seq_no, ts_ns, order_id, token, side, new_price_paise, new_qty);
    }

    static void append_cancel_order(
        std::vector<uint8_t>& buf,
        uint16_t stream_id,
        uint32_t seq_no,
        uint64_t ts_ns,
        uint64_t order_id,
        uint32_t token,
        Side side,
        uint32_t cancel_qty = 0) {
        std::array<uint8_t, STREAM_HEADER_SIZE + 26U> pkt{};
        write_le16(pkt.data(), static_cast<uint16_t>(pkt.size()));
        write_le16(pkt.data() + 2, stream_id);
        write_le32(pkt.data() + 4, seq_no);

        uint8_t* d = pkt.data() + STREAM_HEADER_SIZE;
        d[0] = 'X';
        write_le64(d + 1, ts_ns);
        write_le64(d + 9, order_id);
        write_le32(d + 17, token);
        d[21] = (side == Side::Buy) ? 'B' : 'S';
        write_le32(d + 22, cancel_qty);
        buf.insert(buf.end(), pkt.begin(), pkt.end());
    }

    static void append_trade(
        std::vector<uint8_t>& buf,
        uint16_t stream_id,
        uint32_t seq_no,
        uint64_t ts_ns,
        uint64_t buy_order_id,
        uint64_t sell_order_id,
        uint32_t token,
        int32_t trade_price_paise,
        uint32_t trade_qty,
        Side aggressor_side) {
        std::array<uint8_t, STREAM_HEADER_SIZE + 38U> pkt{};
        write_le16(pkt.data(), static_cast<uint16_t>(pkt.size()));
        write_le16(pkt.data() + 2, stream_id);
        write_le32(pkt.data() + 4, seq_no);

        uint8_t* d = pkt.data() + STREAM_HEADER_SIZE;
        d[0] = 'T';
        write_le64(d + 1, ts_ns);
        write_le64(d + 9, buy_order_id);
        write_le64(d + 17, sell_order_id);
        write_le32(d + 25, token);
        write_le32(d + 29, static_cast<uint32_t>(trade_price_paise));
        write_le32(d + 33, trade_qty);
        d[37] = (aggressor_side == Side::Buy) ? 'B' : 'S';
        buf.insert(buf.end(), pkt.begin(), pkt.end());
    }

private:
    static void append_order_msg(
        std::vector<uint8_t>& buf,
        char msg_type,
        uint16_t stream_id,
        uint32_t seq_no,
        uint64_t ts_ns,
        uint64_t order_id,
        uint32_t token,
        Side side,
        int32_t price_paise,
        uint32_t qty) {
        std::array<uint8_t, STREAM_HEADER_SIZE + 30U> pkt{};
        write_le16(pkt.data(), static_cast<uint16_t>(pkt.size()));
        write_le16(pkt.data() + 2, stream_id);
        write_le32(pkt.data() + 4, seq_no);

        uint8_t* d = pkt.data() + STREAM_HEADER_SIZE;
        d[0] = static_cast<uint8_t>(msg_type);
        write_le64(d + 1, ts_ns);
        write_le64(d + 9, order_id);
        write_le32(d + 17, token);
        d[21] = (side == Side::Buy) ? 'B' : 'S';
        write_le32(d + 22, static_cast<uint32_t>(price_paise));
        write_le32(d + 26, qty);
        buf.insert(buf.end(), pkt.begin(), pkt.end());
    }
};

/// Translates NSE MTBT events for a given security token (or 0 for all tokens)
/// into matching-engine commands using integer tick scaling (e.g., tick_paise = 5 for INR 0.05).
class NseTbtBookAdapter {
public:
    explicit NseTbtBookAdapter(uint32_t target_token = 0, Price tick_paise = 5) noexcept
        : target_token_(target_token),
          tick_paise_(tick_paise > 0 ? tick_paise : 1) {}

    template <typename SubmitFn, typename CancelFn, typename ModifyFn>
    void translate(
        const DecodedMtbtMsg& msg,
        SubmitFn&& emit_submit,
        CancelFn&& emit_cancel,
        ModifyFn&& emit_modify) {
        if (target_token_ != 0 && msg.token != target_token_) {
            return;
        }

        switch (msg.type) {
        case MsgType::NewOrder: {
            const Price ticks = paise_to_ticks(msg.price_paise);
            tracked_[msg.order_id] = TrackedOrder{ticks, msg.quantity, msg.side};
            emit_submit(OrderRequest{
                .order_id = msg.order_id,
                .trader_id = 0,
                .price = ticks,
                .qty = msg.quantity,
                .display_qty = 0,
                .side = msg.side,
                .type = OrderType::Limit,
                .stp = StpPolicy::None,
                .timestamp = msg.timestamp_ns,
            });
            break;
        }
        case MsgType::ModifyOrder: {
            auto it = tracked_.find(msg.order_id);
            const Price ticks = paise_to_ticks(msg.price_paise);
            if (it == tracked_.end()) {
                tracked_[msg.order_id] = TrackedOrder{ticks, msg.quantity, msg.side};
                emit_submit(OrderRequest{
                    .order_id = msg.order_id,
                    .trader_id = 0,
                    .price = ticks,
                    .qty = msg.quantity,
                    .display_qty = 0,
                    .side = msg.side,
                    .type = OrderType::Limit,
                    .stp = StpPolicy::None,
                    .timestamp = msg.timestamp_ns,
                });
                break;
            }
            it->second.price = ticks;
            it->second.qty = msg.quantity;
            emit_modify(ModifyRequest{
                .order_id = msg.order_id,
                .new_price = ticks,
                .new_qty = msg.quantity,
                .timestamp = msg.timestamp_ns,
            });
            break;
        }
        case MsgType::CancelOrder: {
            auto it = tracked_.find(msg.order_id);
            if (it == tracked_.end()) {
                break;
            }
            if (msg.quantity == 0 || msg.quantity >= it->second.qty) {
                tracked_.erase(it);
                emit_cancel(msg.order_id);
            } else {
                it->second.qty -= msg.quantity;
                emit_modify(ModifyRequest{
                    .order_id = msg.order_id,
                    .new_price = it->second.price,
                    .new_qty = it->second.qty,
                    .timestamp = msg.timestamp_ns,
                });
            }
            break;
        }
        case MsgType::Trade: {
            // Update resting counterparty tracking (buy_order_id if Sell aggressor, else sell_order_id).
            const OrderId maker_id = (msg.side == Side::Buy) ? msg.sell_order_id : msg.order_id;
            auto it = tracked_.find(maker_id);
            if (it == tracked_.end()) {
                break;
            }
            if (msg.quantity >= it->second.qty) {
                tracked_.erase(it);
            } else {
                it->second.qty -= msg.quantity;
            }
            const OrderId synthetic_taker = (1ULL << 62U) | next_trade_seq_++;
            emit_submit(OrderRequest{
                .order_id = synthetic_taker,
                .trader_id = 0,
                .price = paise_to_ticks(msg.price_paise),
                .qty = msg.quantity,
                .display_qty = 0,
                .side = msg.side,
                .type = OrderType::IOC,
                .stp = StpPolicy::None,
                .timestamp = msg.timestamp_ns,
            });
            break;
        }
        default:
            break;
        }
    }

    Price paise_to_ticks(int32_t price_paise) const noexcept {
        const Price t = static_cast<Price>(price_paise) / tick_paise_;
        return t > 0 ? t : 1;
    }

    Price tick_paise() const noexcept { return tick_paise_; }

private:
    struct TrackedOrder {
        Price price = 0;
        Qty qty = 0;
        Side side = Side::Buy;
    };

    uint32_t target_token_;
    Price tick_paise_;
    std::unordered_map<OrderId, TrackedOrder> tracked_;
    uint64_t next_trade_seq_ = 1;
};

} // namespace lob::nse_tbt

