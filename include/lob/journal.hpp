#pragma once

#include "lob/order_book_concept.hpp"
#include "lob/types.hpp"

#include <cstdint>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <stdexcept>
#include <vector>

namespace lob {

enum class CommandKind : uint8_t {
    Submit = 1,
    Cancel = 2,
    Modify = 3,
    Shutdown = 255,
};

/// Fixed 64-byte (single cache line) command envelope used across both the
/// Lock-Free SPSC Ring Buffer and the Binary Write-Ahead Journal.
struct alignas(64) EngineCommand {
    OrderId order_id = INVALID_ORDER_ID;
    Price price = INVALID_PRICE;
    Timestamp timestamp = 0;
    uint64_t enqueue_tsc = 0;
    Qty qty = 0;
    Qty display_qty = 0;
    TraderId trader_id = 0;
    CommandKind kind = CommandKind::Submit;
    Side side = Side::Buy;
    OrderType type = OrderType::Limit;
    StpPolicy stp = StpPolicy::None;
    uint8_t reserved[16]{};

    static EngineCommand make_submit(const OrderRequest& req, uint64_t tsc = 0) noexcept {
        EngineCommand cmd{};
        cmd.order_id = req.order_id;
        cmd.price = req.price;
        cmd.timestamp = req.timestamp;
        cmd.enqueue_tsc = tsc;
        cmd.qty = req.qty;
        cmd.display_qty = req.display_qty;
        cmd.trader_id = req.trader_id;
        cmd.kind = CommandKind::Submit;
        cmd.side = req.side;
        cmd.type = req.type;
        cmd.stp = req.stp;
        return cmd;
    }

    static EngineCommand make_cancel(OrderId id, uint64_t tsc = 0) noexcept {
        EngineCommand cmd{};
        cmd.order_id = id;
        cmd.enqueue_tsc = tsc;
        cmd.kind = CommandKind::Cancel;
        return cmd;
    }

    static EngineCommand make_modify(const ModifyRequest& mod, uint64_t tsc = 0) noexcept {
        EngineCommand cmd{};
        cmd.order_id = mod.order_id;
        cmd.price = mod.new_price;
        cmd.timestamp = mod.timestamp;
        cmd.enqueue_tsc = tsc;
        cmd.qty = mod.new_qty;
        cmd.kind = CommandKind::Modify;
        return cmd;
    }

    static EngineCommand make_shutdown() noexcept {
        EngineCommand cmd{};
        cmd.kind = CommandKind::Shutdown;
        return cmd;
    }

    OrderRequest to_order_request() const noexcept {
        return OrderRequest{
            .order_id = order_id,
            .trader_id = trader_id,
            .price = price,
            .qty = qty,
            .display_qty = display_qty,
            .side = side,
            .type = type,
            .stp = stp,
            .timestamp = timestamp,
        };
    }

    ModifyRequest to_modify_request() const noexcept {
        return ModifyRequest{
            .order_id = order_id,
            .new_price = price,
            .new_qty = qty,
            .timestamp = timestamp,
        };
    }
};

static_assert(sizeof(EngineCommand) == 64, "EngineCommand must occupy exactly one 64-byte cache line");

template <OrderBookEngine Engine, ExecutionSink Sink>
inline OrderAck execute_command(Engine& engine, const EngineCommand& cmd, Sink& sink) {
    switch (cmd.kind) {
    case CommandKind::Submit:
        return engine.submit_order(cmd.to_order_request(), sink);
    case CommandKind::Cancel:
        return engine.cancel_order(cmd.order_id);
    case CommandKind::Modify:
        return engine.modify_order(cmd.to_modify_request(), sink);
    default:
        return OrderAck{};
    }
}

struct JournalHeader {
    char magic[4] = {'L', 'O', 'B', '1'};
    uint32_t version = 1;
    uint64_t record_size = sizeof(EngineCommand);
};

static_assert(sizeof(JournalHeader) == 16);

/// Buffered binary write-ahead journal for deterministic crash-recovery & replay.
class BinaryJournalWriter {
public:
    explicit BinaryJournalWriter(const std::filesystem::path& path, std::size_t flush_batch = 4096)
        : out_(path, std::ios::binary | std::ios::trunc) {
        if (!out_) {
            throw std::runtime_error("Failed to open journal file for writing");
        }
        buffer_.reserve(flush_batch);
        JournalHeader hdr{};
        out_.write(reinterpret_cast<const char*>(&hdr), sizeof(hdr));
    }

    ~BinaryJournalWriter() {
        flush();
    }

    void append(const EngineCommand& cmd) {
        buffer_.push_back(cmd);
        if (buffer_.size() == buffer_.capacity()) {
            flush();
        }
    }

    void flush() {
        if (!buffer_.empty() && out_) {
            out_.write(
                reinterpret_cast<const char*>(buffer_.data()),
                static_cast<std::streamsize>(buffer_.size() * sizeof(EngineCommand)));
            buffer_.clear();
        }
        if (out_) {
            out_.flush();
        }
    }

private:
    std::ofstream out_;
    std::vector<EngineCommand> buffer_;
};

/// Replays a binary journal sequentially into any OrderBookEngine.
template <OrderBookEngine Engine, ExecutionSink Sink>
inline std::size_t replay_journal(const std::filesystem::path& path, Engine& engine, Sink& sink) {
    std::ifstream in(path, std::ios::binary);
    if (!in) {
        throw std::runtime_error("Failed to open journal file for reading");
    }

    JournalHeader hdr{};
    in.read(reinterpret_cast<char*>(&hdr), sizeof(hdr));
    if (!in || std::memcmp(hdr.magic, "LOB1", 4) != 0 || hdr.version != 1 ||
        hdr.record_size != sizeof(EngineCommand)) {
        throw std::runtime_error("Invalid or incompatible LOB journal header");
    }

    constexpr std::size_t CHUNK = 4096;
    std::vector<EngineCommand> buf(CHUNK);
    std::size_t count = 0;

    while (in) {
        in.read(
            reinterpret_cast<char*>(buf.data()),
            static_cast<std::streamsize>(CHUNK * sizeof(EngineCommand)));
        const std::streamsize bytes = in.gcount();
        const std::size_t recs = static_cast<std::size_t>(bytes) / sizeof(EngineCommand);
        for (std::size_t i = 0; i < recs; ++i) {
            if (buf[i].kind == CommandKind::Shutdown) {
                continue;
            }
            execute_command(engine, buf[i], sink);
            ++count;
        }
    }
    return count;
}

} // namespace lob

