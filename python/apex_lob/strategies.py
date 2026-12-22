"""Quantitative Market-Making (Avellaneda-Stoikov vs. Naive MM) & Execution Impact Simulators.

Strictly causal (zero lookahead): quotes posted at step t-1 (around fair[t-1]) face step t's
shocks & order flow (real adverse selection!) before quotes are refreshed around fair[t].
All orders, cancels, and fills execute directly on the compiled C++20 Limit Order Book engine.
"""

from __future__ import annotations

import math
import random
from dataclasses import dataclass
from typing import Any

from .engine import CppOrderBook, OrderType, Side, TICK_SIZE


@dataclass(frozen=True)
class SimParams:
    steps: int = 600
    seed: int = 42
    sigma_ticks: float = 1.6          # Per-step fair-value volatility in ticks
    gamma: float = 0.08               # Avellaneda-Stoikov inventory risk-aversion parameter
    kappa: float = 1.5                # Order-book arrival intensity decay parameter
    toxic_prob: float = 0.14          # Probability of informed directional jump (adverse selection)
    quote_size: int = 10              # Shares quoted per side
    max_inventory: int = 60           # Hard risk inventory cap
    naive_half_spread_ticks: int = 2  # Fixed symmetric half-spread for baseline Naive MM


def _generate_market_events(params: SimParams) -> list[dict[str, Any]]:
    """Pre-generate a deterministic, apples-to-apples stream of fair-price moves & market orders."""
    rng = random.Random(params.seed)
    fair = 10000.0  # $100.00
    events: list[dict[str, Any]] = []

    for step in range(params.steps):
        prev_fair = fair
        is_toxic = rng.random() < params.toxic_prob
        if is_toxic:
            # Informed directional shock: fair jumps, and informed trader sweeps stale t-1 quotes up to new fair!
            jump_dir = 1 if rng.random() < 0.5 else -1
            jump_size = jump_dir * rng.uniform(3.0, 6.0)
            fair = max(1000.0, fair + jump_size)
            aggressor_orders = [
                {
                    "side": Side.BUY if jump_dir > 0 else Side.SELL,
                    "qty": rng.randint(10, 20),
                    # Informed trader buys up to new fair[t] (picking off stale asks placed around fair[t-1]!)
                    "limit_price_ticks": max(1, int(round(fair))),
                    "toxic": True,
                }
            ]
        else:
            fair = max(1000.0, fair + rng.gauss(0.0, params.sigma_ticks))
            aggressor_orders = []
            # Uninformed exponential-intensity retail orders around prev_fair (lambda(delta) = A * exp(-kappa * delta))
            n_orders = 2 if rng.random() < 0.6 else 1
            for _ in range(n_orders):
                side = Side.BUY if rng.random() < 0.5 else Side.SELL
                reach = rng.expovariate(max(0.2, params.kappa / 2.0))
                lim = prev_fair + reach if side == Side.BUY else prev_fair - reach
                aggressor_orders.append(
                    {
                        "side": side,
                        "qty": rng.randint(5, 12),
                        "limit_price_ticks": max(1, int(round(lim))),
                        "toxic": False,
                    }
                )

        events.append(
            {
                "step": step,
                "prev_fair_ticks": prev_fair,
                "fair_ticks": fair,
                "bg_bid_qty": rng.randint(15, 35),
                "bg_ask_qty": rng.randint(15, 35),
                "aggressors": aggressor_orders,
            }
        )
    return events


def _run_single_mm_policy(
    policy_name: str,
    events: list[dict[str, Any]],
    params: SimParams,
) -> dict[str, Any]:
    """Strictly causal market-making loop on a real C++20 OrderBook (zero lookahead)."""
    next_oid = 1
    cash_ticks = 0.0
    inventory = 0
    mm_bid_id = 0
    mm_ask_id = 0
    bg_ids: list[int] = []

    pnl_series: list[float] = []
    inv_series: list[int] = []
    mid_series: list[float] = []
    step_returns: list[float] = []
    mm_fills: list[tuple[int, int, int, int]] = []  # (step, side_sign, fill_px_ticks, qty)

    prev_mtm_usd = 0.0
    peak_mtm_usd = 0.0
    max_dd_usd = 0.0
    total_traded_qty = 0
    post_only_rejects = 0

    sigma2 = params.sigma_ticks ** 2
    # Fixed stationary horizon H_steps = 25 steps so gamma * sigma^2 * tau scales consistently with per-step sigma
    horizon_steps = 25.0

    def _refresh_quotes(book: CppOrderBook, ref_fair: float, bg_bid_q: int, bg_ask_q: int, step_idx: int) -> None:
        nonlocal next_oid, mm_bid_id, mm_ask_id, post_only_rejects
        ref_int = int(round(ref_fair))

        for oid_bg in bg_ids:
            book.cancel(oid_bg)
        bg_ids.clear()

        # Background book sits wider (4..7 ticks out) so passive MM controls inside spread
        for depth_offset in (4, 5, 7):
            b_id = next_oid
            next_oid += 1
            book.submit(b_id, Side.BUY, OrderType.LIMIT, max(1, ref_int - depth_offset), bg_bid_q)
            bg_ids.append(b_id)

            a_id = next_oid
            next_oid += 1
            book.submit(a_id, Side.SELL, OrderType.LIMIT, ref_int + depth_offset, bg_ask_q)
            bg_ids.append(a_id)

        if mm_bid_id:
            book.cancel(mm_bid_id)
            mm_bid_id = 0
        if mm_ask_id:
            book.cancel(mm_ask_id)
            mm_ask_id = 0

        if policy_name == "avellaneda_stoikov":
            # Smoothly decaying stationary horizon tau in [0.2, 1.0] * effective scale
            rem_frac = max(0.25, (len(events) - step_idx) / float(max(1, len(events))))
            eff_tau = 0.25 * horizon_steps * rem_frac
            reservation = ref_fair - (inventory * params.gamma * sigma2 * (eff_tau / 10.0))
            opt_spread = (params.gamma * sigma2 * (eff_tau / 10.0)) + (2.0 / max(params.gamma, 1e-4)) * math.log(
                1.0 + (params.gamma / max(params.kappa, 1e-4))
            )
            half_sp = max(1.0, min(6.0, 0.5 * opt_spread))
            bid_px = int(math.floor(reservation - half_sp))
            ask_px = int(math.ceil(reservation + half_sp))
            if ask_px <= bid_px:
                ask_px = bid_px + 1
        else:
            hs = max(1, int(params.naive_half_spread_ticks))
            bid_px = ref_int - hs
            ask_px = ref_int + hs

        # Clamp passive maker quotes strictly inside opposing best so inventory-skewed POST_ONLY quotes never self-reject!
        st = book.stats()
        if st.best_ask_ticks > 0 and bid_px >= st.best_ask_ticks:
            bid_px = st.best_ask_ticks - 1
        if st.best_bid_ticks > 0 and ask_px <= st.best_bid_ticks:
            ask_px = st.best_bid_ticks + 1

        if inventory < params.max_inventory and bid_px > 0:
            oid = next_oid
            next_oid += 1
            res = book.submit(oid, Side.BUY, OrderType.POST_ONLY, bid_px, params.quote_size)
            if res.status.name == "ACCEPTED":
                mm_bid_id = oid
            else:
                post_only_rejects += 1

        if inventory > -params.max_inventory and ask_px > 0:
            oid = next_oid
            next_oid += 1
            res = book.submit(oid, Side.SELL, OrderType.POST_ONLY, ask_px, params.quote_size)
            if res.status.name == "ACCEPTED":
                mm_ask_id = oid
            else:
                post_only_rejects += 1

    with CppOrderBook(pool_capacity=65536) as book:
        # Step 0 initial resting quotes placed strictly BEFORE first shock using initial fair = 10000.0
        if events:
            _refresh_quotes(book, events[0]["prev_fair_ticks"], events[0]["bg_bid_qty"], events[0]["bg_ask_qty"], 0)

        for ev in events:
            step = ev["step"]
            fair = float(ev["fair_ticks"])

            # 1. Execute step t aggressors against EXISTING resting quotes from t-1 (ZERO lookahead!)
            book.pop_fills(512)
            for agg in ev["aggressors"]:
                oid = next_oid
                next_oid += 1
                book.submit(oid, agg["side"], OrderType.IOC, int(agg["limit_price_ticks"]), int(agg["qty"]))

            while True:
                fills = book.pop_fills(512)
                if not fills:
                    break
                for f in fills:
                    if f.maker_order_id == mm_bid_id:
                        inventory += f.qty
                        cash_ticks -= f.price_ticks * f.qty
                        total_traded_qty += f.qty
                        mm_fills.append((step, +1, f.price_ticks, f.qty))
                    elif f.maker_order_id == mm_ask_id:
                        inventory -= f.qty
                        cash_ticks += f.price_ticks * f.qty
                        total_traded_qty += f.qty
                        mm_fills.append((step, -1, f.price_ticks, f.qty))

            # 2. Mark-to-market at step t's realized fair value
            mtm_usd = (cash_ticks + inventory * fair) * TICK_SIZE
            step_returns.append(mtm_usd - prev_mtm_usd)
            prev_mtm_usd = mtm_usd

            if mtm_usd > peak_mtm_usd:
                peak_mtm_usd = mtm_usd
            dd = peak_mtm_usd - mtm_usd
            if dd > max_dd_usd:
                max_dd_usd = dd

            pnl_series.append(round(mtm_usd, 2))
            inv_series.append(inventory)
            mid_series.append(round(fair * TICK_SIZE, 2))

            # 3. Refresh quotes around newly observed fair[t] for step t+1
            _refresh_quotes(book, fair, ev["bg_bid_qty"], ev["bg_ask_qty"], step + 1)

    # Fixed-horizon Sharpe (annualized to 252-step trading session, NEVER inflated by sqrt(steps)!)
    if len(step_returns) >= 2:
        mean_r = sum(step_returns) / len(step_returns)
        var_r = sum((r - mean_r) ** 2 for r in step_returns) / (len(step_returns) - 1)
        std_r = math.sqrt(max(0.0, var_r))
        sharpe = (mean_r / std_r) * math.sqrt(252.0) if std_r > 1e-9 else 0.0
    else:
        sharpe = 0.0

    # Quantity-weighted 5-step post-fill Adverse Selection Markout (ticks)
    weighted_mk_num = 0.0
    weighted_mk_den = 0
    for f_step, side_sign, fill_px, f_qty in mm_fills:
        if f_step + 5 < len(events):
            future_fair = float(events[f_step + 5]["fair_ticks"])
            weighted_mk_num += ((future_fair - fill_px) * side_sign) * f_qty
            weighted_mk_den += f_qty
    avg_markout_ticks = (weighted_mk_num / weighted_mk_den) if weighted_mk_den > 0 else 0.0

    inv_abs_max = max((abs(q) for q in inv_series), default=0)
    inv_rms = math.sqrt(sum(q * q for q in inv_series) / len(inv_series)) if inv_series else 0.0

    return {
        "policy": policy_name,
        "final_pnl_usd": round(pnl_series[-1] if pnl_series else 0.0, 2),
        "max_drawdown_usd": round(max_dd_usd, 2),
        "sharpe": round(sharpe, 2),
        "fill_count": len(mm_fills),
        "traded_volume": total_traded_qty,
        "final_inventory": inventory,
        "max_abs_inventory": inv_abs_max,
        "inventory_rms": round(inv_rms, 2),
        "avg_5step_markout_ticks": round(avg_markout_ticks, 2),
        "post_only_rejects": post_only_rejects,
        "pnl_series": pnl_series,
        "inv_series": inv_series,
        "mid_series": mid_series,
    }


def run_market_making_comparison(params: SimParams) -> dict[str, Any]:
    """Compare Avellaneda-Stoikov vs. Naive Symmetric MM on identical causal C++20 order flow."""
    events = _generate_market_events(params)
    as_res = _run_single_mm_policy("avellaneda_stoikov", events, params)
    naive_res = _run_single_mm_policy("naive_symmetric", events, params)
    return {
        "params": {
            "steps": params.steps,
            "seed": params.seed,
            "sigma_ticks": params.sigma_ticks,
            "gamma": params.gamma,
            "kappa": params.kappa,
            "toxic_prob": params.toxic_prob,
            "quote_size": params.quote_size,
            "max_inventory": params.max_inventory,
        },
        "avellaneda_stoikov": as_res,
        "naive_symmetric": naive_res,
    }


def run_execution_impact_benchmark(parent_qty: int = 400, twap_slices: int = 20, seed: int = 42) -> dict[str, Any]:
    """Fair Implementation Shortfall (bps) comparison of Market Sweep vs. TWAP on C++20 OrderBook."""
    if parent_qty < 20 or parent_qty > 5000:
        raise ValueError("parent_qty must be in [20, 5000]")
    if twap_slices < 2 or twap_slices > 100:
        raise ValueError("twap_slices must be in [2, 100]")

    qty_per_level = 35
    levels_needed = max(25, (parent_qty // qty_per_level) + 8)

    def _seed_book(book: CppOrderBook, start_oid: int, mid_ticks: int) -> int:
        oid = start_oid
        for lvl in range(1, levels_needed + 1):
            book.submit(oid, Side.SELL, OrderType.LIMIT, mid_ticks + lvl, qty_per_level)
            oid += 1
            book.submit(oid, Side.BUY, OrderType.LIMIT, max(1, mid_ticks - lvl), qty_per_level)
            oid += 1
        book.pop_fills(512)
        return oid

    arrival_mid_ticks = 10000  # $100.00
    arrival_px = arrival_mid_ticks * TICK_SIZE

    # 1. Immediate Market Sweep (walks deep up ask ladder; exact tick-notional accounting!)
    with CppOrderBook(max(4096, levels_needed * 4)) as book_sweep:
        oid = _seed_book(book_sweep, 1, arrival_mid_ticks)
        book_sweep.submit(oid, Side.BUY, OrderType.MARKET, 0, parent_qty)
        sweep_notional_ticks = 0
        sweep_filled = 0
        while True:
            fills = book_sweep.pop_fills(512)
            if not fills:
                break
            for f in fills:
                sweep_notional_ticks += f.price_ticks * f.qty
                sweep_filled += f.qty
        sweep_avg = ((sweep_notional_ticks / sweep_filled) * TICK_SIZE) if sweep_filled > 0 else 0.0
        sweep_slip_bps = ((sweep_avg - arrival_px) / arrival_px) * 10_000.0 if sweep_filled > 0 else 0.0

    # 2. TWAP Execution (symmetric zero-mean noise + small positive permanent impact per slice)
    rng = random.Random(seed)
    rem = parent_qty
    twap_notional_ticks = 0
    twap_filled = 0
    mid = float(arrival_mid_ticks)
    with CppOrderBook(max(8192, levels_needed * 4)) as book_twap:
        oid = 1
        for s_idx in range(twap_slices):
            slices_left = twap_slices - s_idx
            slice_qty = min(rem, max(1, (rem + slices_left - 1) // slices_left))
            if slice_qty <= 0:
                break
            book_twap.reset()
            oid = _seed_book(book_twap, oid + 1, int(round(mid)))
            book_twap.submit(oid + 1, Side.BUY, OrderType.MARKET, 0, slice_qty)
            oid += 2
            while True:
                fills = book_twap.pop_fills(512)
                if not fills:
                    break
                for f in fills:
                    twap_notional_ticks += f.price_ticks * f.qty
                    twap_filled += f.qty
            rem -= slice_qty
            # Single-draw symmetric zero-mean noise + modest positive permanent impact proportional to slice_qty
            u = rng.random()
            noise = 1.0 if u < 0.25 else (-1.0 if u < 0.50 else 0.0)
            perm_impact = 0.004 * slice_qty
            mid = max(1000.0, mid + perm_impact + noise)

    twap_avg = ((twap_notional_ticks / twap_filled) * TICK_SIZE) if twap_filled > 0 else 0.0
    twap_slip_bps = ((twap_avg - arrival_px) / arrival_px) * 10_000.0 if twap_filled > 0 else 0.0

    return {
        "parent_qty": parent_qty,
        "twap_slices": twap_slices,
        "arrival_price_usd": arrival_px,
        "market_sweep": {
            "filled_qty": sweep_filled,
            "avg_fill_price_usd": round(sweep_avg, 4),
            "implementation_shortfall_bps": round(sweep_slip_bps, 2),
        },
        "twap": {
            "filled_qty": twap_filled,
            "avg_fill_price_usd": round(twap_avg, 4),
            "implementation_shortfall_bps": round(twap_slip_bps, 2),
        },
        "bps_saved_by_twap": round(sweep_slip_bps - twap_slip_bps, 2),
    }
