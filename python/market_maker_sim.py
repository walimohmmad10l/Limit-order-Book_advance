"""
Market-Making & Order-Book Imbalance Strategy Simulator on top of C++20 V3BitmapOrderBook.

Compares two market-making strategies on identical L3 simulated order flow:
1. Naive Symmetric MM: quotes fixed spread around mid-price.
2. Skewed OBI MM (Avellaneda-Stoikov style): computes L1 microprice using Order Book Imbalance
   and shifts reservation price by inventory skew (-gamma * inventory), quoting PostOnly orders.
"""

from __future__ import annotations

import math
import os
import random
import sys
from dataclasses import dataclass

# Allow importing build/lob_py*.pyd directly from repo root or python/
REPO_ROOT = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))
BUILD_DIR = os.path.join(REPO_ROOT, "build")
if BUILD_DIR not in sys.path:
    sys.path.insert(0, BUILD_DIR)

import lob_py  # type: ignore  # noqa: E402


@dataclass
class StrategyStats:
    name: str
    fills: int = 0
    post_only_rejects: int = 0
    cash: float = 0.0
    inventory: int = 0
    max_abs_inv: int = 0
    peak_pnl: float = 0.0
    max_drawdown: float = 0.0
    pnl_steps: list[float] | None = None

    def __post_init__(self) -> None:
        if self.pnl_steps is None:
            self.pnl_steps = []

    def record_trade(self, is_buy: bool, price: int, qty: int) -> None:
        self.fills += 1
        if is_buy:
            self.cash -= price * qty
            self.inventory += qty
        else:
            self.cash += price * qty
            self.inventory -= qty
        self.max_abs_inv = max(self.max_abs_inv, abs(self.inventory))

    def mark_to_market(self, mid: float) -> float:
        pnl = self.cash + self.inventory * mid
        self.pnl_steps.append(pnl)
        self.peak_pnl = max(self.peak_pnl, pnl)
        self.max_drawdown = max(self.max_drawdown, self.peak_pnl - pnl)
        return pnl


def compute_sharpe(pnl_series: list[float]) -> float:
    if len(pnl_series) < 2:
        return 0.0
    diffs = [pnl_series[i] - pnl_series[i - 1] for i in range(1, len(pnl_series))]
    mean = sum(diffs) / len(diffs)
    var = sum((d - mean) ** 2 for d in diffs) / max(1, len(diffs) - 1)
    std = math.sqrt(var)
    if std < 1e-9:
        return 0.0
    return (mean / std) * math.sqrt(len(diffs))


def run_simulation(skewed_obi: bool, seed: int = 42, steps: int = 12_000) -> StrategyStats:
    rng = random.Random(seed)
    book = lob_py.OrderBook(min_price=8_000, max_price=12_000, max_orders=100_000)

    MM_TRADER = 999
    BG_TRADER = 1
    TAKER_TRADER = 2

    stats = StrategyStats(name="Skewed-OBI MM" if skewed_obi else "Naive Symmetric MM")
    fair_price = 10_000.0
    next_id = 1
    bg_live_ids: list[int] = []
    mm_bid_id: int | None = None
    mm_ask_id: int | None = None
    mm_orders: dict[int, tuple[int, int]] = {}  # order_id -> (side, qty)

    # Seed initial resting book around 10,000
    for offset in range(2, 16):
        for side, p in ((lob_py.BUY, 10_000 - offset), (lob_py.SELL, 10_000 + offset)):
            oid = next_id
            next_id += 1
            book.submit_order(oid, side, p, 20, lob_py.LIMIT, BG_TRADER)
            bg_live_ids.append(oid)

    def process_trades(trades: list[tuple]) -> None:
        for _, maker_id, taker_id, maker_tr, taker_tr, price, qty, taker_side in trades:
            if maker_tr == MM_TRADER and maker_id in mm_orders:
                mm_side, _ = mm_orders[maker_id]
                stats.record_trade(mm_side == lob_py.BUY, price, qty)
            if taker_tr == MM_TRADER:
                stats.record_trade(taker_side == lob_py.BUY, price, qty)

    for step in range(steps):
        # Mean-reverting Ornstein-Uhlenbeck fair value + occasional micro-drift shock
        fair_price += 0.02 * (10_000.0 - fair_price) + rng.gauss(0.0, 0.85)
        if step % 400 == 0:
            fair_price += rng.choice([-4.0, 4.0])
        fair_tick = max(8_200, min(11_800, int(round(fair_price))))

        # 1. Background flow: passive liquidity + occasional informed taker
        roll = rng.random()
        if roll < 0.55:
            side = lob_py.BUY if rng.random() < 0.5 else lob_py.SELL
            dist = rng.randint(1, 10)
            p = fair_tick - dist if side == lob_py.BUY else fair_tick + dist
            oid = next_id
            next_id += 1
            _, _, _, _, trades = book.submit_order(
                oid, side, p, rng.randint(5, 25), lob_py.LIMIT, BG_TRADER
            )
            process_trades(trades)
            bg_live_ids.append(oid)
        elif roll < 0.75 and bg_live_ids:
            idx = rng.randrange(len(bg_live_ids))
            cid = bg_live_ids[idx]
            bg_live_ids[idx] = bg_live_ids[-1]
            bg_live_ids.pop()
            book.cancel_order(cid)
        else:
            # Informed taker tends to trade toward fair_price vs current mid
            tob = book.top_of_book()
            best_bid, _, best_ask, _ = tob
            if best_bid > 0 and best_ask > 0:
                mid = 0.5 * (best_bid + best_ask)
                # Slightly informed flow toward fair_price
                p_buy = 0.72 if fair_price > mid else 0.28
            else:
                p_buy = 0.5
            side = lob_py.BUY if rng.random() < p_buy else lob_py.SELL
            oid = next_id
            next_id += 1
            _, _, _, _, trades = book.submit_order(
                oid, side, 0, rng.randint(3, 18), lob_py.MARKET, TAKER_TRADER
            )
            process_trades(trades)

        # 2. Re-quote Market Maker every 2 ticks
        if step % 2 == 0:
            if mm_bid_id is not None:
                book.cancel_order(mm_bid_id)
                mm_orders.pop(mm_bid_id, None)
                mm_bid_id = None
            if mm_ask_id is not None:
                book.cancel_order(mm_ask_id)
                mm_orders.pop(mm_ask_id, None)
                mm_ask_id = None

            best_bid, bid_q, best_ask, ask_q = book.top_of_book()
            if best_bid > 0 and best_ask > 0:
                mid = 0.5 * (best_bid + best_ask)
                if skewed_obi and (bid_q + ask_q) > 0:
                    obi = (bid_q - ask_q) / float(bid_q + ask_q)
                    microprice = mid + 0.5 * (best_ask - best_bid) * obi
                    reservation = microprice - 0.08 * stats.inventory
                    half_spread = 2.0 + 0.02 * abs(stats.inventory)
                else:
                    reservation = mid
                    half_spread = 2.0

                q_bid = int(math.floor(reservation - half_spread))
                q_ask = int(math.ceil(reservation + half_spread))
                if q_bid >= q_ask:
                    q_ask = q_bid + 1

                MAX_INV = 120
                if stats.inventory < MAX_INV:
                    oid = next_id
                    next_id += 1
                    status, _, _, _, _ = book.submit_order(
                        oid, lob_py.BUY, q_bid, 10, lob_py.POST_ONLY, MM_TRADER
                    )
                    if status == lob_py.ACK_ACCEPTED:
                        mm_bid_id = oid
                        mm_orders[oid] = (lob_py.BUY, 10)
                    elif status == lob_py.ACK_REJECTED:
                        stats.post_only_rejects += 1

                if stats.inventory > -MAX_INV:
                    oid = next_id
                    next_id += 1
                    status, _, _, _, _ = book.submit_order(
                        oid, lob_py.SELL, q_ask, 10, lob_py.POST_ONLY, MM_TRADER
                    )
                    if status == lob_py.ACK_ACCEPTED:
                        mm_ask_id = oid
                        mm_orders[oid] = (lob_py.SELL, 10)
                    elif status == lob_py.ACK_REJECTED:
                        stats.post_only_rejects += 1

        best_bid, _, best_ask, _ = book.top_of_book()
        mark = 0.5 * (best_bid + best_ask) if (best_bid > 0 and best_ask > 0) else fair_price
        stats.mark_to_market(mark)

    return stats


def main() -> None:
    naive = run_simulation(skewed_obi=False, seed=2026, steps=12_000)
    skewed = run_simulation(skewed_obi=True, seed=2026, steps=12_000)

    print("=== Quant Trader Market-Making Simulation (C++20 V3 Book + Python) ===")
    print(f"{'Strategy':<20} {'Fills':>7} {'PO_Rej':>7} {'EndInv':>8} {'MaxInv':>8} {'FinalPnL':>12} {'MaxDD':>10} {'Sharpe':>8}")
    print("-" * 86)
    for s in (naive, skewed):
        final_pnl = s.pnl_steps[-1] if s.pnl_steps else 0.0
        sharpe = compute_sharpe(s.pnl_steps or [])
        print(
            f"{s.name:<20} {s.fills:>7} {s.post_only_rejects:>7} "
            f"{s.inventory:>8} {s.max_abs_inv:>8} {final_pnl:>12.2f} {s.max_drawdown:>10.2f} {sharpe:>8.2f}"
        )


if __name__ == "__main__":
    main()

