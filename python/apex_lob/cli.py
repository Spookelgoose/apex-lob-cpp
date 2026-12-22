"""CLI entrypoint for ApexLOB Quant Simulation & Interactive Demo Server."""

from __future__ import annotations

import argparse
import sys
import webbrowser
from typing import Optional

from .strategies import SimParams, run_execution_impact_benchmark, run_market_making_comparison
from .web_server import ApexDemoServer


def build_parser() -> argparse.ArgumentParser:
    p = argparse.ArgumentParser(
        prog="apex_lob",
        description="ApexLOB: C++20 Low-Latency Limit Order Book + Quant Market-Making Lab",
    )
    sub = p.add_subparsers(dest="cmd", required=True)

    p_srv = sub.add_parser("serve", help="Start interactive web demo on http://127.0.0.1:8790/")
    p_srv.add_argument("--port", type=int, default=8790)
    p_srv.add_argument("--open", action="store_true")

    p_sim = sub.add_parser("sim-mm", help="Run Avellaneda-Stoikov vs Naive MM comparison on C++20 engine")
    p_sim.add_argument("--steps", type=int, default=600)
    p_sim.add_argument("--seed", type=int, default=42)
    p_sim.add_argument("--gamma", type=float, default=0.08)
    p_sim.add_argument("--toxic", type=float, default=0.14)

    p_ex = sub.add_parser("sim-exec", help="Run TWAP vs Market Sweep implementation shortfall benchmark")
    p_ex.add_argument("--qty", type=int, default=400)
    p_ex.add_argument("--slices", type=int, default=20)
    return p


def main(argv: Optional[list[str]] = None) -> int:
    args = build_parser().parse_args(argv)
    if args.cmd == "sim-mm":
        res = run_market_making_comparison(
            SimParams(steps=args.steps, seed=args.seed, gamma=args.gamma, toxic_prob=args.toxic)
        )
        for key in ("avellaneda_stoikov", "naive_symmetric"):
            r = res[key]
            print(
                f"{key:20s} | PnL ${r['final_pnl_usd']:+8.2f} | Sharpe {r['sharpe']:+5.2f} | "
                f"MaxDD ${r['max_drawdown_usd']:7.2f} | Max|Inv| {r['max_abs_inventory']:3d} | "
                f"Fills {r['fill_count']:4d} | 5-Step Markout {r['avg_5step_markout_ticks']:+5.2f} ticks"
            )
        return 0

    if args.cmd == "sim-exec":
        res = run_execution_impact_benchmark(parent_qty=args.qty, twap_slices=args.slices)
        print(f"Parent Order: BUY {res['parent_qty']} shares (Arrival Mid ${res['arrival_price_usd']:.2f})")
        print(
            f"  Market Sweep : Avg ${res['market_sweep']['avg_fill_price_usd']:.4f} | "
            f"Slippage {res['market_sweep']['implementation_shortfall_bps']:+.2f} bps"
        )
        print(
            f"  TWAP ({res['twap_slices']:2d} sl): Avg ${res['twap']['avg_fill_price_usd']:.4f} | "
            f"Slippage {res['twap']['implementation_shortfall_bps']:+.2f} bps "
            f"(Saved {res['bps_saved_by_twap']:+.2f} bps)"
        )
        return 0

    if args.cmd == "serve":
        srv = ApexDemoServer(host="127.0.0.1", port=args.port)
        url = f"http://127.0.0.1:{args.port}/"
        print(f"ApexLOB Interactive Demo running at {url} (Press Ctrl+C to stop)")
        if args.open:
            webbrowser.open(url)
        try:
            srv.serve_forever()
        except KeyboardInterrupt:
            print("\nStopping ApexLOB demo server...")
        finally:
            srv.server_close()
        return 0
    return 1
