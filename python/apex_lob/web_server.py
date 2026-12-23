"""Loopback-only interactive recruiter demo web server for ApexLOB (C++20 + Python)."""

from __future__ import annotations

import datetime as dt
import json
import logging
import math
import threading
import time
import urllib.parse
from http import HTTPStatus
from http.server import BaseHTTPRequestHandler, ThreadingHTTPServer
from pathlib import Path
from typing import Any

from . import __version__
from .engine import CppOrderBook, OrderType, Side, TICK_SIZE
from .strategies import SimParams, run_execution_impact_benchmark, run_market_making_comparison

logger = logging.getLogger(__name__)

STATIC_DIR = Path(__file__).parent / "static"
STATIC_FILES = {
    "index.html": "text/html; charset=utf-8",
    "styles.css": "text/css; charset=utf-8",
    "app.js": "application/javascript; charset=utf-8",
}
MAX_BODY_BYTES = 65_536
MAX_PLAYGROUND_ORDERS = 2000


def _reject_json_constant(token: str) -> Any:
    raise ValueError(f"Non-finite JSON constant rejected: {token}")


def _parse_int(val: Any, name: str) -> int:
    if isinstance(val, bool) or val is None:
        raise ValueError(f"{name} must be an integer")
    if isinstance(val, float) and (not math.isfinite(val) or not val.is_integer()):
        raise ValueError(f"{name} must be a finite integer")
    try:
        return int(val)
    except (TypeError, ValueError, OverflowError) as exc:
        raise ValueError(f"{name} must be a valid integer") from exc


def _parse_float(val: Any, name: str) -> float:
    if isinstance(val, bool) or val is None:
        raise ValueError(f"{name} must be a number")
    try:
        f = float(val)
    except (TypeError, ValueError, OverflowError) as exc:
        raise ValueError(f"{name} must be a valid number") from exc
    if not math.isfinite(f):
        raise ValueError(f"{name} must be finite")
    return f

ORDER_TYPE_MAP = {
    "LIMIT": OrderType.LIMIT,
    "MARKET": OrderType.MARKET,
    "IOC": OrderType.IOC,
    "FOK": OrderType.FOK,
    "POST_ONLY": OrderType.POST_ONLY,
}
SIDE_MAP = {"BUY": Side.BUY, "SELL": Side.SELL}


def _seed_playground_book(book: CppOrderBook) -> tuple[int, list[dict[str, Any]]]:
    """Seed a clean, realistic 8-level L2 order book centered at $100.00."""
    book.reset()
    oid = 1
    resting: list[dict[str, Any]] = []
    # Bids: 99.98 down to 99.91; Asks: 100.02 up to 100.09
    sizes = [25, 40, 55, 70, 90, 110, 140, 180]
    for i, qty in enumerate(sizes):
        b_px = 9998 - i
        book.submit(oid, Side.BUY, OrderType.LIMIT, b_px, qty)
        resting.append({"order_id": oid, "side": "BUY", "price": round(b_px * TICK_SIZE, 2), "qty": qty})
        oid += 1

        a_px = 10002 + i
        book.submit(oid, Side.SELL, OrderType.LIMIT, a_px, qty)
        resting.append({"order_id": oid, "side": "SELL", "price": round(a_px * TICK_SIZE, 2), "qty": qty})
        oid += 1
    while book.pop_fills(512):
        pass
    return oid, resting


class PlaygroundState:
    """Thread-safe live C++20 OrderBook session for the interactive playground."""

    def __init__(self) -> None:
        self.lock = threading.Lock()
        self.book = CppOrderBook(pool_capacity=16384)
        self.tape: list[dict[str, Any]] = []
        self.next_oid, _ = _seed_playground_book(self.book)

    def close(self) -> None:
        with self.lock:
            self.book.close()

    def reset(self) -> dict[str, Any]:
        with self.lock:
            self.tape.clear()
            self.next_oid, _ = _seed_playground_book(self.book)
            return self._snapshot_locked()

    def submit_order(self, side_s: str, type_s: str, price: float, qty: int) -> dict[str, Any]:
        side_k = str(side_s or "").strip().upper()
        type_k = str(type_s or "").strip().upper()
        if side_k not in SIDE_MAP:
            raise ValueError("side must be BUY or SELL")
        if type_k not in ORDER_TYPE_MAP:
            raise ValueError("order_type must be LIMIT, MARKET, IOC, FOK, or POST_ONLY")
        if not isinstance(qty, int) or qty < 1 or qty > 100_000:
            raise ValueError("qty must be an integer between 1 and 100,000")

        otype = ORDER_TYPE_MAP[type_k]
        price_ticks = 0
        if otype != OrderType.MARKET:
            if not (math.isfinite(price) and 0.01 <= price <= 100_000.0):
                raise ValueError("price must be finite and between $0.01 and $100,000")
            price_ticks = int(round(price / TICK_SIZE))

        with self.lock:
            if otype in (OrderType.LIMIT, OrderType.POST_ONLY) and self.book.stats().active_orders >= MAX_PLAYGROUND_ORDERS:
                raise ValueError(f"Playground reached max resting order cap ({MAX_PLAYGROUND_ORDERS}); click Reset L2 Book.")
            oid = self.next_oid
            self.next_oid += 1
            res = self.book.submit(oid, SIDE_MAP[side_k], otype, price_ticks, qty)
            while True:
                batch = self.book.pop_fills(256)
                if not batch:
                    break
                for f in batch:
                    self.tape.insert(
                        0,
                        {
                            "seq_no": f.seq_no,
                            "maker_id": f.maker_order_id,
                            "taker_id": f.taker_order_id,
                            "price": f.price,
                            "qty": f.qty,
                            "aggressor": f.aggressor_side.name,
                        },
                    )
            self.tape = self.tape[:40]
            snap = self._snapshot_locked()
            snap["last_result"] = {
                "order_id": res.order_id,
                "status": res.status.name,
                "filled_qty": res.filled_qty,
                "remaining_qty": res.remaining_qty,
                "avg_fill_price": res.avg_fill_price,
                "fill_count": res.fill_count,
            }
            return snap

    def cancel_order(self, order_id: int) -> dict[str, Any]:
        if not isinstance(order_id, int) or order_id <= 0:
            raise ValueError("order_id must be a positive integer")
        with self.lock:
            ok = self.book.cancel(order_id)
            snap = self._snapshot_locked()
            snap["cancel_ok"] = ok
            snap["cancelled_order_id"] = order_id
            return snap

    def snapshot(self) -> dict[str, Any]:
        with self.lock:
            return self._snapshot_locked()

    def _snapshot_locked(self) -> dict[str, Any]:
        bids, asks = self.book.get_depth(10)
        st = self.book.stats()
        return {
            "bids": [{"price": l.price, "qty": l.total_qty, "orders": l.order_count} for l in bids],
            "asks": [{"price": l.price, "qty": l.total_qty, "orders": l.order_count} for l in asks],
            "stats": {
                "best_bid": st.best_bid,
                "best_ask": st.best_ask,
                "spread_ticks": st.spread_ticks,
                "spread_usd": round(st.spread_ticks * TICK_SIZE, 2),
                "mid": round(st.mid_ticks * TICK_SIZE, 2),
                "obi": st.order_book_imbalance,
                "active_orders": st.active_orders,
                "total_orders": st.total_orders_submitted,
                "total_fills": st.total_fills,
                "total_volume": st.total_volume,
                "last_trade": round(st.last_trade_ticks * TICK_SIZE, 2) if st.last_trade_ticks > 0 else 0.0,
            },
            "tape": list(self.tape[:20]),
            "next_order_id": self.next_oid,
        }


class ApexDemoServer(ThreadingHTTPServer):
    allow_reuse_address = True

    def __init__(self, host: str = "127.0.0.1", port: int = 8790) -> None:
        if host not in {"127.0.0.1", "localhost", "::1"}:
            raise ValueError("ApexLOB Demo Server is loopback-only (127.0.0.1)")
        self.playground = PlaygroundState()
        super().__init__((host, port), ApexDemoHandler)

    def server_close(self) -> None:
        try:
            self.playground.close()
        finally:
            super().server_close()


class ApexDemoHandler(BaseHTTPRequestHandler):
    server: ApexDemoServer

    def log_message(self, format: str, *args: Any) -> None:
        logger.debug("%s - %s", self.address_string(), format % args)

    def _send_json(self, status: int, payload: dict[str, Any]) -> None:
        body = json.dumps(payload, ensure_ascii=True, allow_nan=False).encode("utf-8")
        self.send_response(status)
        self.send_header("Content-Type", "application/json; charset=utf-8")
        self.send_header("Content-Length", str(len(body)))
        self.send_header("Cache-Control", "no-store")
        self.send_header("X-Content-Type-Options", "nosniff")
        self.send_header("X-Frame-Options", "DENY")
        self.end_headers()
        self.wfile.write(body)

    def _send_static(self, filename: str) -> None:
        if filename not in STATIC_FILES:
            self._send_json(HTTPStatus.NOT_FOUND, {"error": "Not found"})
            return
        fp = STATIC_DIR / filename
        if not fp.exists():
            self._send_json(HTTPStatus.NOT_FOUND, {"error": "Missing static file"})
            return
        data = fp.read_bytes()
        self.send_response(HTTPStatus.OK)
        self.send_header("Content-Type", STATIC_FILES[filename])
        self.send_header("Content-Length", str(len(data)))
        self.send_header("Cache-Control", "no-cache")
        self.send_header("X-Content-Type-Options", "nosniff")
        self.send_header("X-Frame-Options", "DENY")
        self.send_header(
            "Content-Security-Policy",
            "default-src 'self'; style-src 'self' 'unsafe-inline'; script-src 'self'; img-src 'self' data:; base-uri 'none'; frame-ancestors 'none'",
        )
        self.end_headers()
        self.wfile.write(data)

    def _check_origin(self) -> bool:
        origin = self.headers.get("Origin")
        if origin:
            host = urllib.parse.urlparse(origin).hostname
            if host not in {"127.0.0.1", "localhost", "::1"}:
                return False
        return True

    def _check_host(self) -> bool:
        host_hdr = self.headers.get("Host")
        if host_hdr:
            hostname = urllib.parse.urlparse(f"http://{host_hdr}").hostname
            if hostname not in {"127.0.0.1", "localhost", "::1"}:
                return False
        return True

    def _read_json(self) -> dict[str, Any]:
        raw_len = self.headers.get("Content-Length")
        if raw_len is None:
            return {}
        try:
            length = int(raw_len)
        except ValueError as exc:
            raise ValueError("Invalid Content-Length") from exc
        if length < 0 or length > MAX_BODY_BYTES:
            raise ValueError("Invalid JSON body size")
        if length == 0:
            return {}
        data = json.loads(self.rfile.read(length).decode("utf-8"), parse_constant=_reject_json_constant)
        if not isinstance(data, dict):
            raise ValueError("JSON root must be an object")
        return data

    def do_GET(self) -> None:
        if not self._check_host():
            self._send_json(HTTPStatus.FORBIDDEN, {"error": "Invalid Host header"})
            return
        path = urllib.parse.urlparse(self.path).path
        if path in {"/", "/index.html"}:
            self._send_static("index.html")
            return
        if path.startswith("/static/"):
            self._send_static(path[len("/static/") :])
            return
        if path == "/health":
            self._send_json(
                HTTPStatus.OK,
                {"status": "ok", "version": __version__, "timestamp_utc": dt.datetime.now(dt.timezone.utc).isoformat()},
            )
            return
        if path == "/api/book":
            self._send_json(HTTPStatus.OK, self.server.playground.snapshot())
            return
        self._send_json(HTTPStatus.NOT_FOUND, {"error": "Endpoint not found"})

    def do_POST(self) -> None:
        if not self._check_host() or not self._check_origin():
            self._send_json(HTTPStatus.FORBIDDEN, {"error": "Forbidden cross-origin or Host request"})
            return
        path = urllib.parse.urlparse(self.path).path
        try:
            body = self._read_json()

            if path == "/api/simulate-mm":
                steps = _parse_int(body.get("steps", 600), "steps")
                seed = _parse_int(body.get("seed", 42), "seed")
                sigma = _parse_float(body.get("sigma_ticks", 1.6), "sigma_ticks")
                gamma = _parse_float(body.get("gamma", 0.08), "gamma")
                toxic = _parse_float(body.get("toxic_prob", 0.14), "toxic_prob")
                if not (50 <= steps <= 3000):
                    raise ValueError("steps must be in [50, 3000]")
                if not (0.2 <= sigma <= 10.0):
                    raise ValueError("sigma_ticks must be in [0.2, 10.0]")
                if not (0.005 <= gamma <= 1.0):
                    raise ValueError("gamma must be in [0.005, 1.0]")
                if not (0.0 <= toxic <= 0.5):
                    raise ValueError("toxic_prob must be in [0.0, 0.5]")

                t0 = time.perf_counter()
                res = run_market_making_comparison(
                    SimParams(steps=steps, seed=seed, sigma_ticks=sigma, gamma=gamma, toxic_prob=toxic)
                )
                res["elapsed_ms"] = round((time.perf_counter() - t0) * 1000.0, 2)
                self._send_json(HTTPStatus.OK, res)
                return

            if path == "/api/simulate-exec":
                parent_qty = _parse_int(body.get("parent_qty", 400), "parent_qty")
                slices = _parse_int(body.get("twap_slices", 20), "twap_slices")
                seed = _parse_int(body.get("seed", 42), "seed")
                res = run_execution_impact_benchmark(parent_qty=parent_qty, twap_slices=slices, seed=seed)
                self._send_json(HTTPStatus.OK, res)
                return

            if path == "/api/book/order":
                order_type_s = str(body.get("order_type", "LIMIT")).strip().upper()
                px = 0.0 if order_type_s == "MARKET" else _parse_float(body.get("price"), "price")
                snap = self.server.playground.submit_order(
                    side_s=str(body.get("side", "BUY")),
                    type_s=order_type_s,
                    price=px,
                    qty=_parse_int(body.get("qty"), "qty"),
                )
                self._send_json(HTTPStatus.OK, snap)
                return

            if path == "/api/book/cancel":
                snap = self.server.playground.cancel_order(_parse_int(body.get("order_id"), "order_id"))
                self._send_json(HTTPStatus.OK, snap)
                return

            if path == "/api/book/reset":
                self._send_json(HTTPStatus.OK, self.server.playground.reset())
                return

            self._send_json(HTTPStatus.NOT_FOUND, {"error": "Endpoint not found"})
        except (ValueError, TypeError, OverflowError, json.JSONDecodeError) as exc:
            self._send_json(HTTPStatus.BAD_REQUEST, {"error": str(exc)})
        except Exception:
            logger.exception("Unhandled error in ApexLOB demo server")
            self._send_json(HTTPStatus.INTERNAL_SERVER_ERROR, {"error": "Internal server error"})
