#pragma once

#include "lob/flat_order_id_map.hpp"
#include "lob/order_book_concept.hpp"
#include "lob/order_pool.hpp"
#include "lob/price_bitmap.hpp"
#include "lob/types.hpp"

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <vector>

namespace lob {

struct V3Config {
    Price min_price = 1;
    Price max_price = 200'000;
    std::size_t max_orders = 1'000'000;
};

/// V3: Hierarchical Bitmap Price-Ladder Matching Engine.
/// Improves on V2's linear tick scan by adding a 3-level 64-bit occupancy bitmap
/// (PriceBitmap) driven by C++20 <bit> intrinsics (std::countr_zero / std::countl_zero).
/// Advancing best_bid / best_ask, scanning FOK liquidity, and querying L2 depth
/// jump over empty price gaps in O(1) CPU instructions.
class V3BitmapOrderBook {
public:
    explicit V3BitmapOrderBook(V3Config cfg = {})
        : min_price_(cfg.min_price),
          max_price_(cfg.max_price),
          num_ticks_(cfg.max_price >= cfg.min_price
                         ? static_cast<int64_t>(cfg.max_price - cfg.min_price + 1)
                         : 0),
          bids_(static_cast<std::size_t>(num_ticks_)),
          asks_(static_cast<std::size_t>(num_ticks_)),
          bid_bitmap_(static_cast<std::size_t>(num_ticks_)),
          ask_bitmap_(static_cast<std::size_t>(num_ticks_)),
          pool_(cfg.max_orders),
          order_index_(cfg.max_orders),
          best_bid_tick_(-1),
          best_ask_tick_(num_ticks_) {}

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
        if (req.type != OrderType::Market) {
            if (req.price <= INVALID_PRICE) {
                return make_reject(req.order_id, RejectReason::InvalidPrice);
            }
            if (!in_price_range(req.price)) {
                return make_reject(req.order_id, RejectReason::PriceOutOfRange);
            }
        }

        if (req.type == OrderType::PostOnly) {
            if (would_cross(req.side, req.price)) {
                return make_reject(req.order_id, RejectReason::PostOnlyWouldCross);
            }
            if (!insert_resting(req, req.qty)) {
                return make_reject(req.order_id, RejectReason::PoolExhausted);
            }
            return OrderAck{req.order_id, AckStatus::Accepted, RejectReason::None, 0, req.qty, 0};
        }

        if (req.type == OrderType::FOK) {
            const bool fillable = (req.side == Side::Buy)
                ? can_fill_fok<Side::Buy>(req)
                : can_fill_fok<Side::Sell>(req);
            if (!fillable) {
                return make_reject(req.order_id, RejectReason::FokInsufficientLiquidity);
            }
        }

        if (req.side == Side::Buy) {
            return match_and_rest<Side::Buy>(req, sink);
        }
        return match_and_rest<Side::Sell>(req, sink);
    }

    OrderAck cancel_order(OrderId order_id) noexcept {
        const uint32_t idx = order_index_.find(order_id);
        if (idx == NULL_IDX) {
            return make_reject(order_id, RejectReason::UnknownOrder);
        }

        const OrderNode& node = pool_[idx];
        const Qty rem = node.visible_qty + node.hidden_qty;
        const int64_t tick = price_to_tick(node.price);

        if (node.side == Side::Buy) {
            PriceLevel& level = bids_[static_cast<std::size_t>(tick)];
            level_unlink(pool_, level, idx);
            if (level.empty()) {
                bid_bitmap_.clear(static_cast<std::size_t>(tick));
                if (tick == best_bid_tick_) {
                    best_bid_tick_ = bid_bitmap_.find_prev_set(tick - 1);
                }
            }
        } else {
            PriceLevel& level = asks_[static_cast<std::size_t>(tick)];
            level_unlink(pool_, level, idx);
            if (level.empty()) {
                ask_bitmap_.clear(static_cast<std::size_t>(tick));
                if (tick == best_ask_tick_) {
                    best_ask_tick_ = ask_bitmap_.find_next_set(tick + 1);
                }
            }
        }

        order_index_.erase(order_id);
        pool_.free(idx);
        return OrderAck{order_id, AckStatus::Cancelled, RejectReason::None, 0, rem, 0};
    }

    template <ExecutionSink Sink>
    OrderAck modify_order(const ModifyRequest& mod, Sink& sink) {
        const uint32_t idx = order_index_.find(mod.order_id);
        if (idx == NULL_IDX) {
            return make_reject(mod.order_id, RejectReason::UnknownOrder);
        }
        if (mod.new_qty == 0) {
            return make_reject(mod.order_id, RejectReason::InvalidQty);
        }
        if (mod.new_price <= INVALID_PRICE) {
            return make_reject(mod.order_id, RejectReason::InvalidPrice);
        }
        if (!in_price_range(mod.new_price)) {
            return make_reject(mod.order_id, RejectReason::PriceOutOfRange);
        }

        const OrderNode old_node = pool_[idx];
        const Qty old_total = old_node.visible_qty + old_node.hidden_qty;

        if (mod.new_price == old_node.price && mod.new_qty <= old_total) {
            const int64_t tick = price_to_tick(old_node.price);
            PriceLevel& level = (old_node.side == Side::Buy)
                ? bids_[static_cast<std::size_t>(tick)]
                : asks_[static_cast<std::size_t>(tick)];
            reduce_in_place(pool_[idx], level, mod.new_qty);
            return OrderAck{mod.order_id, AckStatus::Modified, RejectReason::None, 0, mod.new_qty, 0};
        }

        cancel_order(mod.order_id);
        OrderRequest replacement{
            .order_id = old_node.order_id,
            .trader_id = old_node.trader_id,
            .price = mod.new_price,
            .qty = mod.new_qty,
            .display_qty = old_node.display_qty,
            .side = old_node.side,
            .type = OrderType::Limit,
            .stp = old_node.stp,
            .timestamp = mod.timestamp,
        };
        return submit_order(replacement, sink);
    }

    TopOfBook top_of_book() const noexcept {
        TopOfBook tob;
        if (best_bid_tick_ >= 0) {
            tob.best_bid = tick_to_price(best_bid_tick_);
            tob.best_bid_qty = bids_[static_cast<std::size_t>(best_bid_tick_)].visible_qty;
        }
        if (best_ask_tick_ < num_ticks_) {
            tob.best_ask = tick_to_price(best_ask_tick_);
            tob.best_ask_qty = asks_[static_cast<std::size_t>(best_ask_tick_)].visible_qty;
        }
        return tob;
    }

    std::vector<L2Level> l2_bids(std::size_t depth) const {
        std::vector<L2Level> out;
        out.reserve(depth);
        for (int64_t t = best_bid_tick_; t >= 0 && out.size() < depth;
             t = bid_bitmap_.find_prev_set(t - 1)) {
            const PriceLevel& lvl = bids_[static_cast<std::size_t>(t)];
            out.push_back(L2Level{tick_to_price(t), lvl.visible_qty, lvl.order_count});
        }
        return out;
    }

    std::vector<L2Level> l2_asks(std::size_t depth) const {
        std::vector<L2Level> out;
        out.reserve(depth);
        for (int64_t t = best_ask_tick_; t < num_ticks_ && out.size() < depth;
             t = ask_bitmap_.find_next_set(t + 1)) {
            const PriceLevel& lvl = asks_[static_cast<std::size_t>(t)];
            out.push_back(L2Level{tick_to_price(t), lvl.visible_qty, lvl.order_count});
        }
        return out;
    }

    std::size_t active_order_count() const noexcept {
        return order_index_.size();
    }

    uint64_t next_trade_seq() const noexcept {
        return next_trade_seq_;
    }

    uint64_t state_hash() const noexcept {
        uint64_t h = FNV1A_OFFSET_BASIS;
        h = fnv1a_mix(h, 0xB1DULL);
        for (int64_t t = best_bid_tick_; t >= 0; t = bid_bitmap_.find_prev_set(t - 1)) {
            h = hash_level(h, tick_to_price(t), bids_[static_cast<std::size_t>(t)]);
        }
        h = fnv1a_mix(h, 0xA5CULL);
        for (int64_t t = best_ask_tick_; t < num_ticks_; t = ask_bitmap_.find_next_set(t + 1)) {
            h = hash_level(h, tick_to_price(t), asks_[static_cast<std::size_t>(t)]);
        }
        return h;
    }

private:
    static OrderAck make_reject(OrderId id, RejectReason reason) noexcept {
        return OrderAck{id, AckStatus::Rejected, reason, 0, 0, 0};
    }

    bool in_price_range(Price p) const noexcept {
        return p >= min_price_ && p <= max_price_;
    }

    int64_t price_to_tick(Price p) const noexcept {
        return p - min_price_;
    }

    Price tick_to_price(int64_t tick) const noexcept {
        return min_price_ + tick;
    }

    bool would_cross(Side side, Price price) const noexcept {
        if (side == Side::Buy) {
            return best_ask_tick_ < num_ticks_ && price >= tick_to_price(best_ask_tick_);
        }
        return best_bid_tick_ >= 0 && price <= tick_to_price(best_bid_tick_);
    }

    template <Side TakerSide>
    bool can_fill_fok(const OrderRequest& req) const noexcept {
        LevelQty available = 0;
        const int64_t limit_tick = price_to_tick(req.price);

        if constexpr (TakerSide == Side::Buy) {
            for (int64_t t = best_ask_tick_; t < num_ticks_ && t <= limit_tick;
                 t = ask_bitmap_.find_next_set(t + 1)) {
                const PriceLevel& lvl = asks_[static_cast<std::size_t>(t)];
                if (scan_level_fok(lvl, req, available)) {
                    return true;
                }
                if (available == UINT64_MAX) {
                    return false;
                }
            }
        } else {
            for (int64_t t = best_bid_tick_; t >= 0 && t >= limit_tick;
                 t = bid_bitmap_.find_prev_set(t - 1)) {
                const PriceLevel& lvl = bids_[static_cast<std::size_t>(t)];
                if (scan_level_fok(lvl, req, available)) {
                    return true;
                }
                if (available == UINT64_MAX) {
                    return false;
                }
            }
        }
        return false;
    }

    bool scan_level_fok(const PriceLevel& lvl, const OrderRequest& req, LevelQty& available) const noexcept {
        uint32_t idx = lvl.head_idx;
        while (idx != NULL_IDX) {
            const OrderNode& maker = pool_[idx];
            const bool is_self = (req.stp != StpPolicy::None &&
                                  req.trader_id != 0 &&
                                  maker.trader_id == req.trader_id);
            if (is_self) {
                if (req.stp == StpPolicy::CancelNewest ||
                    req.stp == StpPolicy::DecrementAndCancel) {
                    available = UINT64_MAX;
                    return false;
                }
                idx = maker.next_idx;
                continue;
            }
            available += static_cast<LevelQty>(maker.visible_qty) + maker.hidden_qty;
            if (available >= req.qty) {
                return true;
            }
            idx = maker.next_idx;
        }
        return false;
    }

    template <Side TakerSide, ExecutionSink Sink>
    OrderAck match_and_rest(const OrderRequest& req, Sink& sink) {
        Qty remaining = req.qty;
        Qty filled = 0;
        uint32_t stp_cancelled = 0;
        bool stp_stop = false;

        const int64_t limit_tick = (req.type == OrderType::Market)
            ? (TakerSide == Side::Buy ? num_ticks_ - 1 : 0)
            : price_to_tick(req.price);

        auto& opp_levels = (TakerSide == Side::Buy) ? asks_ : bids_;
        PriceBitmap& opp_bitmap = (TakerSide == Side::Buy) ? ask_bitmap_ : bid_bitmap_;
        int64_t& opp_best = (TakerSide == Side::Buy) ? best_ask_tick_ : best_bid_tick_;

        auto opp_has_liquidity = [&]() noexcept -> bool {
            if constexpr (TakerSide == Side::Buy) {
                return opp_best < num_ticks_ && opp_best <= limit_tick;
            } else {
                return opp_best >= 0 && opp_best >= limit_tick;
            }
        };

        while (remaining > 0 && opp_has_liquidity()) {
            const int64_t curr_tick = opp_best;
            PriceLevel& level = opp_levels[static_cast<std::size_t>(curr_tick)];
            const Price lvl_price = tick_to_price(curr_tick);

            while (remaining > 0 && !level.empty()) {
                const uint32_t ord_idx = level.head_idx;
                OrderNode& maker = pool_[ord_idx];
                const bool is_self = (req.stp != StpPolicy::None &&
                                      req.trader_id != 0 &&
                                      maker.trader_id == req.trader_id);
                if (is_self) {
                    if (req.stp == StpPolicy::CancelNewest) {
                        stp_stop = true;
                        break;
                    }
                    if (req.stp == StpPolicy::CancelOldest) {
                        const OrderId maker_id = maker.order_id;
                        level_unlink(pool_, level, ord_idx);
                        order_index_.erase(maker_id);
                        pool_.free(ord_idx);
                        ++stp_cancelled;
                        continue;
                    }
                    const Qty maker_total = maker.visible_qty + maker.hidden_qty;
                    const Qty dec = std::min(remaining, maker_total);
                    remaining -= dec;
                    if (dec == maker_total) {
                        const OrderId maker_id = maker.order_id;
                        level_unlink(pool_, level, ord_idx);
                        order_index_.erase(maker_id);
                        pool_.free(ord_idx);
                        ++stp_cancelled;
                    } else {
                        reduce_order_after_stp(level, ord_idx, dec);
                    }
                    if (remaining == 0) {
                        stp_stop = true;
                        break;
                    }
                    continue;
                }

                const Qty exec_qty = std::min(remaining, maker.visible_qty);
                sink.on_trade(Trade{
                    .seq = next_trade_seq_++,
                    .maker_id = maker.order_id,
                    .taker_id = req.order_id,
                    .maker_trader = maker.trader_id,
                    .taker_trader = req.trader_id,
                    .price = lvl_price,
                    .qty = exec_qty,
                    .taker_side = req.side,
                });

                remaining -= exec_qty;
                filled += exec_qty;
                maker.visible_qty -= exec_qty;
                level.visible_qty -= exec_qty;
                level.total_qty -= exec_qty;

                if (maker.visible_qty == 0) {
                    if (maker.hidden_qty > 0) {
                        const Qty refill = std::min(maker.hidden_qty, maker.display_qty);
                        maker.visible_qty = refill;
                        maker.hidden_qty -= refill;
                        level.visible_qty += refill;
                        level_move_to_back(pool_, level, ord_idx);
                    } else {
                        const OrderId maker_id = maker.order_id;
                        level_unlink(pool_, level, ord_idx);
                        order_index_.erase(maker_id);
                        pool_.free(ord_idx);
                    }
                }
            }

            if (level.empty()) {
                opp_bitmap.clear(static_cast<std::size_t>(curr_tick));
                if constexpr (TakerSide == Side::Buy) {
                    opp_best = opp_bitmap.find_next_set(curr_tick + 1);
                } else {
                    opp_best = opp_bitmap.find_prev_set(curr_tick - 1);
                }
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

        if (!insert_resting(req, remaining)) {
            return make_reject(req.order_id, RejectReason::PoolExhausted);
        }
        return OrderAck{req.order_id, AckStatus::Accepted, RejectReason::None, filled, remaining, stp_cancelled};
    }

    void reduce_order_after_stp(PriceLevel& level, uint32_t ord_idx, Qty dec) noexcept {
        OrderNode& maker = pool_[ord_idx];
        level.total_qty -= dec;
        if (dec < maker.visible_qty) {
            maker.visible_qty -= dec;
            level.visible_qty -= dec;
            return;
        }
        const Qty rem_dec = dec - maker.visible_qty;
        level.visible_qty -= maker.visible_qty;
        maker.visible_qty = 0;
        maker.hidden_qty -= rem_dec;

        const Qty refill = std::min(maker.hidden_qty, maker.display_qty);
        maker.visible_qty = refill;
        maker.hidden_qty -= refill;
        level.visible_qty += refill;
        level_move_to_back(pool_, level, ord_idx);
    }

    bool insert_resting(const OrderRequest& req, Qty resting_qty) noexcept {
        const uint32_t idx = pool_.alloc();
        if (idx == NULL_IDX) {
            return false;
        }

        const bool is_iceberg = (req.display_qty > 0 && req.display_qty < resting_qty);
        const Qty vis = is_iceberg ? req.display_qty : resting_qty;
        const Qty hid = resting_qty - vis;

        OrderNode& node = pool_[idx];
        node.order_id = req.order_id;
        node.price = req.price;
        node.visible_qty = vis;
        node.hidden_qty = hid;
        node.display_qty = is_iceberg ? req.display_qty : 0;
        node.trader_id = req.trader_id;
        node.side = req.side;
        node.stp = req.stp;

        if (!order_index_.insert(req.order_id, idx)) {
            pool_.free(idx);
            return false;
        }

        const int64_t tick = price_to_tick(req.price);
        if (req.side == Side::Buy) {
            PriceLevel& lvl = bids_[static_cast<std::size_t>(tick)];
            const bool was_empty = lvl.empty();
            level_push_back(pool_, lvl, idx);
            if (was_empty) {
                bid_bitmap_.set(static_cast<std::size_t>(tick));
            }
            if (tick > best_bid_tick_) {
                best_bid_tick_ = tick;
            }
        } else {
            PriceLevel& lvl = asks_[static_cast<std::size_t>(tick)];
            const bool was_empty = lvl.empty();
            level_push_back(pool_, lvl, idx);
            if (was_empty) {
                ask_bitmap_.set(static_cast<std::size_t>(tick));
            }
            if (tick < best_ask_tick_) {
                best_ask_tick_ = tick;
            }
        }
        return true;
    }

    static void reduce_in_place(OrderNode& node, PriceLevel& level, Qty new_qty) noexcept {
        const Qty old_total = node.visible_qty + node.hidden_qty;
        const Qty delta = old_total - new_qty;
        level.total_qty -= delta;

        if (node.hidden_qty == 0) {
            node.visible_qty = new_qty;
            level.visible_qty -= delta;
            return;
        }
        if (new_qty >= node.visible_qty) {
            node.hidden_qty = new_qty - node.visible_qty;
            return;
        }
        const Qty vis_delta = node.visible_qty - new_qty;
        node.visible_qty = new_qty;
        node.hidden_qty = 0;
        level.visible_qty -= vis_delta;
    }

    uint64_t hash_level(uint64_t h, Price price, const PriceLevel& lvl) const noexcept {
        h = fnv1a_mix(h, static_cast<uint64_t>(price));
        h = fnv1a_mix(h, lvl.visible_qty);
        h = fnv1a_mix(h, lvl.total_qty);
        h = fnv1a_mix(h, static_cast<uint64_t>(lvl.order_count));
        uint32_t idx = lvl.head_idx;
        while (idx != NULL_IDX) {
            const OrderNode& ord = pool_[idx];
            h = fnv1a_mix(h, ord.order_id);
            h = fnv1a_mix(h, ord.visible_qty);
            h = fnv1a_mix(h, ord.hidden_qty);
            idx = ord.next_idx;
        }
        return h;
    }

    Price min_price_;
    Price max_price_;
    int64_t num_ticks_;
    std::vector<PriceLevel> bids_;
    std::vector<PriceLevel> asks_;
    PriceBitmap bid_bitmap_;
    PriceBitmap ask_bitmap_;
    OrderPool pool_;
    FlatOrderIdMap order_index_;
    int64_t best_bid_tick_;
    int64_t best_ask_tick_;
    uint64_t next_trade_seq_ = 1;
};

static_assert(OrderBookEngine<V3BitmapOrderBook>);

} // namespace lob

