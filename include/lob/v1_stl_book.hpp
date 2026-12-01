#pragma once

#include "lob/order_book_concept.hpp"
#include "lob/types.hpp"

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <functional>
#include <list>
#include <map>
#include <unordered_map>
#include <vector>

namespace lob {

/// V1: Textbook STL Limit Order Book & Matching Engine.
/// Uses std::map (red-black tree) for price levels, std::list for FIFO queues,
/// and std::unordered_map for O(1) average order lookup.
///
/// Purpose:
/// 1. 100% readable, spec-exact reference implementation.
/// 2. Differential verification oracle for V2 (Arena/Flat) and V3 (Bitmap Ladder).
/// 3. Baseline benchmark to quantify heap-allocation & pointer-chasing costs.
class V1StlOrderBook {
private:
    struct StlOrder {
        OrderId order_id = INVALID_ORDER_ID;
        TraderId trader_id = 0;
        Price price = INVALID_PRICE;
        Qty visible_qty = 0;
        Qty hidden_qty = 0;
        Qty display_qty = 0;
        Side side = Side::Buy;
        StpPolicy stp = StpPolicy::None;
        Timestamp timestamp = 0;
    };

    struct StlPriceLevel {
        std::list<StlOrder> orders;
        LevelQty visible_qty = 0;
        LevelQty total_qty = 0;
    };

    struct OrderLocator {
        Side side = Side::Buy;
        Price price = INVALID_PRICE;
        std::list<StlOrder>::iterator it;
    };

    using BidMap = std::map<Price, StlPriceLevel, std::greater<Price>>;
    using AskMap = std::map<Price, StlPriceLevel, std::less<Price>>;

public:
    V1StlOrderBook() = default;

    template <ExecutionSink Sink>
    OrderAck submit_order(const OrderRequest& req, Sink& sink) {
        if (req.order_id == INVALID_ORDER_ID) {
            return make_reject(req.order_id, RejectReason::InvalidOrderId);
        }
        if (order_index_.contains(req.order_id)) {
            return make_reject(req.order_id, RejectReason::DuplicateOrderId);
        }
        if (req.qty == 0) {
            return make_reject(req.order_id, RejectReason::InvalidQty);
        }
        if (req.type != OrderType::Market && req.price <= INVALID_PRICE) {
            return make_reject(req.order_id, RejectReason::InvalidPrice);
        }

        if (req.type == OrderType::PostOnly) {
            if (would_cross(req.side, req.price)) {
                return make_reject(req.order_id, RejectReason::PostOnlyWouldCross);
            }
            insert_resting(req, req.qty);
            return OrderAck{req.order_id, AckStatus::Accepted, RejectReason::None, 0, req.qty, 0};
        }

        if (req.type == OrderType::FOK) {
            const bool fillable = (req.side == Side::Buy)
                ? can_fill_fok(asks_, req)
                : can_fill_fok(bids_, req);
            if (!fillable) {
                return make_reject(req.order_id, RejectReason::FokInsufficientLiquidity);
            }
        }

        if (req.side == Side::Buy) {
            return match_and_rest(asks_, req, sink);
        }
        return match_and_rest(bids_, req, sink);
    }

    OrderAck cancel_order(OrderId order_id) {
        const auto idx_it = order_index_.find(order_id);
        if (idx_it == order_index_.end()) {
            return make_reject(order_id, RejectReason::UnknownOrder);
        }

        const OrderLocator loc = idx_it->second;
        const Qty rem = loc.it->visible_qty + loc.it->hidden_qty;

        if (loc.side == Side::Buy) {
            erase_from_side(bids_, loc);
        } else {
            erase_from_side(asks_, loc);
        }
        order_index_.erase(idx_it);

        return OrderAck{order_id, AckStatus::Cancelled, RejectReason::None, 0, rem, 0};
    }

    template <ExecutionSink Sink>
    OrderAck modify_order(const ModifyRequest& mod, Sink& sink) {
        const auto idx_it = order_index_.find(mod.order_id);
        if (idx_it == order_index_.end()) {
            return make_reject(mod.order_id, RejectReason::UnknownOrder);
        }
        if (mod.new_qty == 0) {
            return make_reject(mod.order_id, RejectReason::InvalidQty);
        }
        if (mod.new_price <= INVALID_PRICE) {
            return make_reject(mod.order_id, RejectReason::InvalidPrice);
        }

        const OrderLocator loc = idx_it->second;
        const StlOrder old_order = *loc.it;
        const Qty old_total = old_order.visible_qty + old_order.hidden_qty;

        // Same price and quantity reduction (or unchanged): preserve FIFO priority.
        if (mod.new_price == old_order.price && mod.new_qty <= old_total) {
            if (loc.side == Side::Buy) {
                reduce_in_place(bids_, loc, mod.new_qty, mod.timestamp);
            } else {
                reduce_in_place(asks_, loc, mod.new_qty, mod.timestamp);
            }
            return OrderAck{mod.order_id, AckStatus::Modified, RejectReason::None, 0, mod.new_qty, 0};
        }

        // Price change or quantity increase loses time priority: cancel & re-submit as Limit.
        cancel_order(mod.order_id);
        OrderRequest replacement{
            .order_id = old_order.order_id,
            .trader_id = old_order.trader_id,
            .price = mod.new_price,
            .qty = mod.new_qty,
            .display_qty = old_order.display_qty,
            .side = old_order.side,
            .type = OrderType::Limit,
            .stp = old_order.stp,
            .timestamp = mod.timestamp,
        };
        return submit_order(replacement, sink);
    }

    TopOfBook top_of_book() const noexcept {
        TopOfBook tob;
        if (!bids_.empty()) {
            tob.best_bid = bids_.begin()->first;
            tob.best_bid_qty = bids_.begin()->second.visible_qty;
        }
        if (!asks_.empty()) {
            tob.best_ask = asks_.begin()->first;
            tob.best_ask_qty = asks_.begin()->second.visible_qty;
        }
        return tob;
    }

    std::vector<L2Level> l2_bids(std::size_t depth) const {
        return extract_l2(bids_, depth);
    }

    std::vector<L2Level> l2_asks(std::size_t depth) const {
        return extract_l2(asks_, depth);
    }

    std::size_t active_order_count() const noexcept {
        return order_index_.size();
    }

    uint64_t next_trade_seq() const noexcept {
        return next_trade_seq_;
    }

    /// Deterministic FNV-1a hash of all bid & ask levels and every resting order in FIFO order.
    uint64_t state_hash() const noexcept {
        uint64_t h = FNV1A_OFFSET_BASIS;
        h = hash_side(h, bids_, 0xB1DULL);
        h = hash_side(h, asks_, 0xA5CULL);
        return h;
    }

private:
    static OrderAck make_reject(OrderId id, RejectReason reason) noexcept {
        return OrderAck{id, AckStatus::Rejected, reason, 0, 0, 0};
    }

    static bool price_crosses(Side taker_side, Price taker_price, Price maker_price) noexcept {
        if (taker_side == Side::Buy) {
            return taker_price >= maker_price;
        }
        return taker_price <= maker_price;
    }

    bool would_cross(Side side, Price price) const noexcept {
        if (side == Side::Buy) {
            return !asks_.empty() && price >= asks_.begin()->first;
        }
        return !bids_.empty() && price <= bids_.begin()->first;
    }

    template <typename OppMap>
    static bool can_fill_fok(const OppMap& opp_book, const OrderRequest& req) noexcept {
        LevelQty available = 0;
        for (const auto& [lvl_price, level] : opp_book) {
            if (!price_crosses(req.side, req.price, lvl_price)) {
                break;
            }
            for (const auto& maker : level.orders) {
                const bool is_self = (req.stp != StpPolicy::None &&
                                      req.trader_id != 0 &&
                                      maker.trader_id == req.trader_id);
                if (is_self) {
                    if (req.stp == StpPolicy::CancelNewest ||
                        req.stp == StpPolicy::DecrementAndCancel) {
                        return false;
                    }
                    // CancelOldest skips self-orders and keeps scanning for counterparty liquidity.
                    continue;
                }
                available += static_cast<LevelQty>(maker.visible_qty) + maker.hidden_qty;
                if (available >= req.qty) {
                    return true;
                }
            }
        }
        return false;
    }

    template <typename OppMap, ExecutionSink Sink>
    OrderAck match_and_rest(OppMap& opp_book, const OrderRequest& req, Sink& sink) {
        Qty remaining = req.qty;
        Qty filled = 0;
        uint32_t stp_cancelled = 0;
        bool stp_stop = false;

        while (remaining > 0 && !opp_book.empty()) {
            auto lvl_it = opp_book.begin();
            const Price lvl_price = lvl_it->first;
            if (req.type != OrderType::Market && !price_crosses(req.side, req.price, lvl_price)) {
                break;
            }

            StlPriceLevel& level = lvl_it->second;
            while (remaining > 0 && !level.orders.empty()) {
                auto ord_it = level.orders.begin();
                const bool is_self = (req.stp != StpPolicy::None &&
                                      req.trader_id != 0 &&
                                      ord_it->trader_id == req.trader_id);
                if (is_self) {
                    if (req.stp == StpPolicy::CancelNewest) {
                        stp_stop = true;
                        break;
                    }
                    if (req.stp == StpPolicy::CancelOldest) {
                        level.visible_qty -= ord_it->visible_qty;
                        level.total_qty -= (ord_it->visible_qty + ord_it->hidden_qty);
                        order_index_.erase(ord_it->order_id);
                        level.orders.erase(ord_it);
                        ++stp_cancelled;
                        continue;
                    }
                    // StpPolicy::DecrementAndCancel
                    const Qty maker_total = ord_it->visible_qty + ord_it->hidden_qty;
                    const Qty dec = std::min(remaining, maker_total);
                    remaining -= dec;
                    if (dec == maker_total) {
                        level.visible_qty -= ord_it->visible_qty;
                        level.total_qty -= maker_total;
                        order_index_.erase(ord_it->order_id);
                        level.orders.erase(ord_it);
                        ++stp_cancelled;
                    } else {
                        reduce_order_after_stp(level, ord_it, dec);
                    }
                    if (remaining == 0) {
                        stp_stop = true;
                        break;
                    }
                    continue;
                }

                const Qty exec_qty = std::min(remaining, ord_it->visible_qty);
                sink.on_trade(Trade{
                    .seq = next_trade_seq_++,
                    .maker_id = ord_it->order_id,
                    .taker_id = req.order_id,
                    .maker_trader = ord_it->trader_id,
                    .taker_trader = req.trader_id,
                    .price = lvl_price,
                    .qty = exec_qty,
                    .taker_side = req.side,
                });

                remaining -= exec_qty;
                filled += exec_qty;
                ord_it->visible_qty -= exec_qty;
                level.visible_qty -= exec_qty;
                level.total_qty -= exec_qty;

                if (ord_it->visible_qty == 0) {
                    if (ord_it->hidden_qty > 0) {
                        const Qty refill = std::min(ord_it->hidden_qty, ord_it->display_qty);
                        ord_it->visible_qty = refill;
                        ord_it->hidden_qty -= refill;
                        level.visible_qty += refill;
                        // Replenished iceberg loses time priority at this price level.
                        level.orders.splice(level.orders.end(), level.orders, ord_it);
                    } else {
                        order_index_.erase(ord_it->order_id);
                        level.orders.erase(ord_it);
                    }
                }
            }

            if (level.orders.empty()) {
                opp_book.erase(lvl_it);
            }
            if (stp_stop) {
                break;
            }
        }

        if (remaining == 0) {
            if (filled > 0) {
                return OrderAck{req.order_id, AckStatus::Filled, RejectReason::None, filled, 0, stp_cancelled};
            }
            return OrderAck{req.order_id, AckStatus::Cancelled, RejectReason::StpTriggered, 0, 0, stp_cancelled};
        }

        if (stp_stop) {
            return OrderAck{req.order_id, AckStatus::Cancelled, RejectReason::StpTriggered, filled, 0, stp_cancelled};
        }

        if (req.type == OrderType::Market || req.type == OrderType::IOC) {
            return OrderAck{req.order_id, AckStatus::Cancelled, RejectReason::None, filled, 0, stp_cancelled};
        }

        // OrderType::Limit rests unfilled remainder on its side.
        insert_resting(req, remaining);
        return OrderAck{req.order_id, AckStatus::Accepted, RejectReason::None, filled, remaining, stp_cancelled};
    }

    static void reduce_order_after_stp(
        StlPriceLevel& level,
        std::list<StlOrder>::iterator ord_it,
        Qty dec) {
        level.total_qty -= dec;
        if (dec < ord_it->visible_qty) {
            ord_it->visible_qty -= dec;
            level.visible_qty -= dec;
            return;
        }
        // Consumed all visible qty and part of hidden reserve -> replenish & move to back.
        const Qty rem_dec = dec - ord_it->visible_qty;
        level.visible_qty -= ord_it->visible_qty;
        ord_it->visible_qty = 0;
        ord_it->hidden_qty -= rem_dec;

        const Qty refill = std::min(ord_it->hidden_qty, ord_it->display_qty);
        ord_it->visible_qty = refill;
        ord_it->hidden_qty -= refill;
        level.visible_qty += refill;
        level.orders.splice(level.orders.end(), level.orders, ord_it);
    }

    void insert_resting(const OrderRequest& req, Qty resting_qty) {
        const bool is_iceberg = (req.display_qty > 0 && req.display_qty < resting_qty);
        const Qty vis = is_iceberg ? req.display_qty : resting_qty;
        const Qty hid = resting_qty - vis;

        StlOrder ord{
            .order_id = req.order_id,
            .trader_id = req.trader_id,
            .price = req.price,
            .visible_qty = vis,
            .hidden_qty = hid,
            .display_qty = is_iceberg ? req.display_qty : 0,
            .side = req.side,
            .stp = req.stp,
            .timestamp = req.timestamp,
        };

        if (req.side == Side::Buy) {
            insert_into_side(bids_, ord);
        } else {
            insert_into_side(asks_, ord);
        }
    }

    template <typename SideMap>
    void insert_into_side(SideMap& side_map, const StlOrder& ord) {
        StlPriceLevel& level = side_map[ord.price];
        level.orders.push_back(ord);
        level.visible_qty += ord.visible_qty;
        level.total_qty += static_cast<LevelQty>(ord.visible_qty) + ord.hidden_qty;

        auto it = std::prev(level.orders.end());
        order_index_.emplace(ord.order_id, OrderLocator{ord.side, ord.price, it});
    }

    template <typename SideMap>
    static void erase_from_side(SideMap& side_map, const OrderLocator& loc) {
        auto lvl_it = side_map.find(loc.price);
        StlPriceLevel& level = lvl_it->second;
        level.visible_qty -= loc.it->visible_qty;
        level.total_qty -= (static_cast<LevelQty>(loc.it->visible_qty) + loc.it->hidden_qty);
        level.orders.erase(loc.it);
        if (level.orders.empty()) {
            side_map.erase(lvl_it);
        }
    }

    template <typename SideMap>
    static void reduce_in_place(
        SideMap& side_map,
        const OrderLocator& loc,
        Qty new_qty,
        Timestamp new_ts) {
        StlPriceLevel& level = side_map.find(loc.price)->second;
        const Qty old_total = loc.it->visible_qty + loc.it->hidden_qty;
        const Qty delta = old_total - new_qty;
        level.total_qty -= delta;
        loc.it->timestamp = new_ts;

        if (loc.it->hidden_qty == 0) {
            loc.it->visible_qty = new_qty;
            level.visible_qty -= delta;
            return;
        }
        if (new_qty >= loc.it->visible_qty) {
            loc.it->hidden_qty = new_qty - loc.it->visible_qty;
            return;
        }
        const Qty vis_delta = loc.it->visible_qty - new_qty;
        loc.it->visible_qty = new_qty;
        loc.it->hidden_qty = 0;
        level.visible_qty -= vis_delta;
    }

    template <typename SideMap>
    static std::vector<L2Level> extract_l2(const SideMap& side_map, std::size_t depth) {
        std::vector<L2Level> out;
        out.reserve(std::min(depth, side_map.size()));
        for (const auto& [price, level] : side_map) {
            if (out.size() >= depth) {
                break;
            }
            out.push_back(L2Level{
                .price = price,
                .visible_qty = level.visible_qty,
                .order_count = static_cast<uint32_t>(level.orders.size()),
            });
        }
        return out;
    }

    template <typename SideMap>
    static uint64_t hash_side(uint64_t h, const SideMap& side_map, uint64_t tag) noexcept {
        h = fnv1a_mix(h, tag);
        for (const auto& [price, level] : side_map) {
            h = fnv1a_mix(h, static_cast<uint64_t>(price));
            h = fnv1a_mix(h, level.visible_qty);
            h = fnv1a_mix(h, level.total_qty);
            h = fnv1a_mix(h, static_cast<uint64_t>(level.orders.size()));
            for (const auto& ord : level.orders) {
                h = fnv1a_mix(h, ord.order_id);
                h = fnv1a_mix(h, ord.visible_qty);
                h = fnv1a_mix(h, ord.hidden_qty);
            }
        }
        return h;
    }

    BidMap bids_;
    AskMap asks_;
    std::unordered_map<OrderId, OrderLocator> order_index_;
    uint64_t next_trade_seq_ = 1;
};

static_assert(OrderBookEngine<V1StlOrderBook>);

} // namespace lob

