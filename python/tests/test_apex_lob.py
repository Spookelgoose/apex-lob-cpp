"""End-to-end Python tests for ApexLOB C++20 ctypes bridge, quant strategies, and web server."""

from __future__ import annotations

import json
import threading
import unittest
import urllib.error
import urllib.request
from unittest.mock import patch

from apex_lob import recorder
from apex_lob.engine import CppOrderBook, OrderStatus, OrderType, Side
from apex_lob.strategies import SimParams, run_execution_impact_benchmark, run_market_making_comparison
from apex_lob.web_server import ApexDemoServer


class TestCppBridgeAndStrategies(unittest.TestCase):
    def test_cpp_ctypes_bridge_matching_and_order_types(self) -> None:
        with CppOrderBook(pool_capacity=2048) as book:
            r1 = book.submit(1, Side.SELL, OrderType.LIMIT, 10005, 20)
            r2 = book.submit(2, Side.SELL, OrderType.LIMIT, 10010, 30)
            self.assertEqual(r1.status, OrderStatus.ACCEPTED)
            self.assertEqual(r2.status, OrderStatus.ACCEPTED)

            # PostOnly crossing spread is rejected
            po = book.submit(3, Side.BUY, OrderType.POST_ONLY, 10005, 5)
            self.assertEqual(po.status, OrderStatus.REJECTED)

            # Atomic FOK fails without partial mutation when requesting 60 (>50)
            fok_no = book.submit(4, Side.BUY, OrderType.FOK, 10010, 60)
            self.assertEqual(fok_no.status, OrderStatus.CANCELLED)
            self.assertEqual(book.stats().total_fills, 0)

            # Aggressive IOC sweeps 20 @ 100.05 + 10 @ 100.10 = 30
            ioc = book.submit(5, Side.BUY, OrderType.IOC, 10010, 30)
            self.assertEqual(ioc.status, OrderStatus.FILLED)
            self.assertEqual(ioc.filled_qty, 30)
            fills = book.pop_fills(10)
            self.assertEqual(len(fills), 2)
            self.assertEqual(fills[0].maker_order_id, 1)
            self.assertEqual(fills[1].maker_order_id, 2)

            # O(1) cancel remaining order #2
            self.assertTrue(book.cancel(2))
            self.assertFalse(book.cancel(2))
            self.assertEqual(book.stats().active_orders, 0)

            # Audit regression: FIFO pop_fills drains from front without discarding tail
            for i in range(5):
                book.submit(100 + i, Side.SELL, OrderType.LIMIT, 10010, 1)
            book.submit(200, Side.BUY, OrderType.MARKET, 0, 5)
            first_two = book.pop_fills(2)
            rest_three = book.pop_fills(10)
            self.assertEqual(len(first_two), 2)
            self.assertEqual(len(rest_three), 3)
            self.assertEqual([f.maker_order_id for f in first_two + rest_three], [100, 101, 102, 103, 104])

            # Audit regression: modify does not inflate submit/cancel counters & preserves PostOnly
            book.reset()
            book.submit(300, Side.SELL, OrderType.LIMIT, 10010, 10)
            book.submit(301, Side.BUY, OrderType.POST_ONLY, 10000, 10)
            # Modifying PostOnly to cross spread MUST reject without cancelling resting order
            bad_mod = book.modify(301, 10010, 10)
            self.assertEqual(bad_mod.status, OrderStatus.REJECTED)
            self.assertEqual(book.stats().best_bid_ticks, 10000)

        # Audit regression: use-after-close raises RuntimeError instead of silent failure
        with self.assertRaises(RuntimeError):
            book.stats()

        # Audit regression: negative pool_capacity rejected in Python before C++
        with self.assertRaises(ValueError):
            CppOrderBook(pool_capacity=-1)

        # Audit regression H6: strict enum & batch limit validation + empty pop_fills zero-alloc fast path
        with CppOrderBook(pool_capacity=256) as b2:
            self.assertEqual(b2.pop_fills(16384), [])
            for bad_side in (-1, 2, True):
                with self.assertRaises(ValueError):
                    b2.submit(1, bad_side, OrderType.LIMIT, 10000, 10)  # type: ignore[arg-type]
            for bad_type in (-1, 5, False):
                with self.assertRaises(ValueError):
                    b2.submit(1, Side.BUY, bad_type, 10000, 10)  # type: ignore[arg-type]
            for bad_lim in (0, -5, 16385, True):
                with self.assertRaises(ValueError):
                    b2.get_depth(bad_lim)  # type: ignore[arg-type]
                with self.assertRaises(ValueError):
                    b2.pop_fills(bad_lim)  # type: ignore[arg-type]

    def test_recorder_url_quotes_symbol(self) -> None:
        seen_urls: list[str] = []

        def fake_get(url: str, timeout: float = 8.0) -> dict[str, object]:
            seen_urls.append(url)
            return {"data": []}

        with patch.object(recorder, "_http_get_json", side_effect=fake_get):
            recorder.fetch_okx_l2_top("BTC-USDT&evil=1")
            recorder.fetch_okx_recent_trades("ETH/USDT?x=2", limit=10)
        self.assertIn("instId=BTC-USDT%26evil%3D1&sz=5", seen_urls[0])
        self.assertIn("instId=ETH%2FUSDT%3Fx%3D2&limit=10", seen_urls[1])

    def test_avellaneda_stoikov_controls_inventory_and_twap_reduces_slippage(self) -> None:
        p = SimParams(steps=400, seed=42, gamma=0.12, sigma_ticks=1.8, toxic_prob=0.15)
        res1 = run_market_making_comparison(p)
        res2 = run_market_making_comparison(p)
        self.assertEqual(res1["avellaneda_stoikov"]["final_pnl_usd"], res2["avellaneda_stoikov"]["final_pnl_usd"])
        self.assertGreater(res1["avellaneda_stoikov"]["fill_count"], 0)
        self.assertLess(res1["avellaneda_stoikov"]["inventory_rms"], res1["naive_symmetric"]["inventory_rms"])

        # Audit regression: large parent_qty > 840 fills 100% on BOTH Market Sweep and TWAP!
        ex = run_execution_impact_benchmark(parent_qty=1200, twap_slices=20, seed=42)
        self.assertEqual(ex["market_sweep"]["filled_qty"], 1200)
        self.assertEqual(ex["twap"]["filled_qty"], 1200)
        self.assertGreater(ex["bps_saved_by_twap"], 0.0)


class TestApexWebServer(unittest.TestCase):
    def test_demo_server_endpoints_and_security(self) -> None:
        srv = ApexDemoServer(host="127.0.0.1", port=0)
        port = srv.server_address[1]
        t = threading.Thread(target=srv.serve_forever, daemon=True)
        t.start()
        base = f"http://127.0.0.1:{port}"
        try:
            with urllib.request.urlopen(f"{base}/health") as r:
                self.assertEqual(r.status, 200)
                self.assertEqual(json.loads(r.read())["status"], "ok")

            with urllib.request.urlopen(f"{base}/api/book") as r:
                snap = json.loads(r.read())
                self.assertGreater(len(snap["bids"]), 0)
                self.assertGreater(len(snap["asks"]), 0)

            # Submit aggressive order through HTTP -> C++20 engine
            req_ord = urllib.request.Request(
                f"{base}/api/book/order",
                data=json.dumps({"side": "BUY", "order_type": "IOC", "price": 100.05, "qty": 30}).encode(),
                headers={"Content-Type": "application/json"},
                method="POST",
            )
            with urllib.request.urlopen(req_ord) as r:
                body = json.loads(r.read())
                self.assertEqual(body["last_result"]["filled_qty"], 30)

            # Audit regression: bool/null/NaN JSON rejected cleanly with 400 (not 500!)
            for bad_payload in (
                b'{"side":"BUY","order_type":"LIMIT","price":null,"qty":10}',
                b'{"side":"BUY","order_type":"LIMIT","price":100.0,"qty":true}',
                b'{"side":"BUY","order_type":"LIMIT","price":Infinity,"qty":10}',
            ):
                req_bad = urllib.request.Request(
                    f"{base}/api/book/order",
                    data=bad_payload,
                    headers={"Content-Type": "application/json"},
                    method="POST",
                )
                with self.assertRaises(urllib.error.HTTPError) as ctx_b:
                    urllib.request.urlopen(req_bad)
                self.assertEqual(ctx_b.exception.code, 400)

            # CSRF cross-origin rejected
            req_csrf = urllib.request.Request(
                f"{base}/api/book/reset",
                data=b"{}",
                headers={"Content-Type": "application/json", "Origin": "https://evil.example"},
                method="POST",
            )
            with self.assertRaises(urllib.error.HTTPError) as ctx:
                urllib.request.urlopen(req_csrf)
            self.assertEqual(ctx.exception.code, 403)
        finally:
            srv.shutdown()
            srv.server_close()


if __name__ == "__main__":
    unittest.main()
