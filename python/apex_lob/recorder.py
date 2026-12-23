"""Zero-dependency real exchange L2 order-book & millisecond trade tape recorder.

Captures public BTC-USDT (or any OKX spot pair) L2 top-of-book depth snapshots
and real executed trades via either REST polling or a hardened stdlib RFC 6455
WebSocket client (`bbo-tbt` + `trades`), writing a strictly time-sorted integer
tick CSV consumable directly by the C++20 latency-race replay engine.

CSV schema:
    ts_us,kind,side,price_ticks,qty_lots
"""

from __future__ import annotations

import base64
import csv
import hashlib
import json
import os
import select
import socket
import ssl
import struct
import time
import urllib.error
import urllib.parse
import urllib.request
from dataclasses import dataclass
from pathlib import Path
from typing import Any


OKX_BASE = "https://www.okx.com/api/v5/market"
OKX_WS_HOST = "ws.okx.com"
OKX_WS_PORT = 8443
OKX_WS_PATH = "/ws/v5/public"
WS_MAGIC_GUID = "258EAFA5-E914-47DA-95CA-C5AB0DC85B11"
MAX_WS_HEADER_BYTES = 65536
MAX_WS_FRAME_BYTES = 16 * 1024 * 1024


@dataclass(frozen=True)
class TapeEvent:
    ts_us: int
    kind: str  # "Q" or "T"
    side: str  # "B" or "S"
    price_ticks: int
    qty_lots: int


def _http_get_json(url: str, timeout: float = 8.0) -> dict[str, Any]:
    req = urllib.request.Request(
        url,
        headers={"User-Agent": "ApexLOB-Recorder/1.0", "Accept": "application/json"},
        method="GET",
    )
    with urllib.request.urlopen(req, timeout=timeout) as resp:
        return json.loads(resp.read().decode("utf-8"))


def fetch_okx_l2_top(symbol: str = "BTC-USDT", tick_scale: int = 10, lot_scale: int = 10000) -> list[TapeEvent]:
    """Fetch top-of-book Bid & Ask price + depth from OKX public L2 order book."""
    q_sym = urllib.parse.quote(str(symbol), safe="")
    data = _http_get_json(f"{OKX_BASE}/books?instId={q_sym}&sz=5")
    items = data.get("data") or []
    if not items:
        return []
    book = items[0]
    ts_ms = int(book.get("ts") or int(time.time() * 1000))
    ts_us = ts_ms * 1000
    events: list[TapeEvent] = []
    bids = book.get("bids") or []
    asks = book.get("asks") or []
    if bids:
        px = int(round(float(bids[0][0]) * tick_scale))
        qty = int(round(float(bids[0][1]) * lot_scale))
        if px > 0 and qty > 0:
            events.append(TapeEvent(ts_us, "Q", "B", px, qty))
    if asks:
        px = int(round(float(asks[0][0]) * tick_scale))
        qty = int(round(float(asks[0][1]) * lot_scale))
        if px > 0 and qty > 0:
            events.append(TapeEvent(ts_us, "Q", "S", px, qty))
    return events


def fetch_okx_recent_trades(
    symbol: str = "BTC-USDT",
    limit: int = 100,
    tick_scale: int = 10,
    lot_scale: int = 10000,
) -> list[tuple[str, TapeEvent]]:
    """Fetch recent executed trades with exchange millisecond timestamps."""
    q_sym = urllib.parse.quote(str(symbol), safe="")
    data = _http_get_json(f"{OKX_BASE}/trades?instId={q_sym}&limit={int(limit)}")
    items = data.get("data") or []
    out: list[tuple[str, TapeEvent]] = []
    for t in items:
        tid = str(t.get("tradeId", ""))
        ts_us = int(t["ts"]) * 1000
        side = "B" if str(t.get("side", "")).lower() == "buy" else "S"
        px = int(round(float(t["px"]) * tick_scale))
        qty = int(round(float(t["sz"]) * lot_scale))
        if px > 0 and qty > 0:
            out.append((tid, TapeEvent(ts_us, "T", side, px, qty)))
    return out


def _write_events_csv(out_path: Path, events: list[TapeEvent]) -> dict[str, Any]:
    out_path.parent.mkdir(parents=True, exist_ok=True)
    events.sort(key=lambda e: (e.ts_us, 0 if e.kind == "Q" else 1, e.side))
    with out_path.open("w", newline="", encoding="utf-8") as fh:
        w = csv.writer(fh)
        w.writerow(["ts_us", "kind", "side", "price_ticks", "qty_lots"])
        for e in events:
            w.writerow([e.ts_us, e.kind, e.side, e.price_ticks, e.qty_lots])
    n_q = sum(1 for e in events if e.kind == "Q")
    n_t = sum(1 for e in events if e.kind == "T")
    span_sec = ((events[-1].ts_us - events[0].ts_us) / 1e6) if len(events) >= 2 else 0.0
    return {"quote_events": n_q, "trade_events": n_t, "total_events": len(events), "span_sec": round(span_sec, 2)}


def record_okx_session(
    out_path: Path,
    *,
    symbol: str = "BTC-USDT",
    duration_sec: float = 20.0,
    poll_interval_sec: float = 0.25,
    tick_scale: int = 10,
    lot_scale: int = 10000,
) -> dict[str, Any]:
    """Record live OKX L2 quotes + executed trades via REST polling."""
    out_path = Path(out_path)
    events: list[TapeEvent] = []
    seen_trade_ids: set[str] = set()
    t_end = time.monotonic() + max(1.0, float(duration_sec))
    polls = 0
    errors = 0

    while True:
        polls += 1
        try:
            events.extend(fetch_okx_l2_top(symbol, tick_scale=tick_scale, lot_scale=lot_scale))
            for tid, ev in fetch_okx_recent_trades(symbol, limit=100, tick_scale=tick_scale, lot_scale=lot_scale):
                if tid and tid not in seen_trade_ids:
                    seen_trade_ids.add(tid)
                    events.append(ev)
        except (urllib.error.URLError, TimeoutError, ValueError, KeyError, OSError):
            errors += 1

        if time.monotonic() >= t_end:
            break
        time.sleep(max(0.1, poll_interval_sec))

    q_ts = [e.ts_us for e in events if e.kind == "Q"]
    if q_ts:
        min_q = min(q_ts) - 5_000_000
        events = [e for e in events if e.ts_us >= min_q]

    stats = _write_events_csv(out_path, events)
    return {
        "out_path": str(out_path),
        "symbol": symbol,
        "polls": polls,
        "errors": errors,
        "tick_scale": tick_scale,
        "lot_scale": lot_scale,
        **stats,
    }


class _BufferedWsClient:
    """Hardened stdlib RFC 6455 client: buffered handshake carryover, Sec-WebSocket-Accept check, fragmentation, Ping/Pong."""

    def __init__(self, sock: ssl.SSLSocket, initial_buf: bytes = b"") -> None:
        self.sock = sock
        self._buf = bytearray(initial_buf)

    def send_frame(self, opcode: int, payload: bytes) -> None:
        mask = os.urandom(4)
        header = bytearray([0x80 | (opcode & 0x0F)])
        n = len(payload)
        if n < 126:
            header.append(0x80 | n)
        elif n < 65536:
            header.append(0x80 | 126)
            header.extend(struct.pack("!H", n))
        else:
            header.append(0x80 | 127)
            header.extend(struct.pack("!Q", n))
        header.extend(mask)
        masked = bytes(b ^ mask[i & 3] for i, b in enumerate(payload))
        self.sock.sendall(bytes(header) + masked)

    def send_text(self, text: str) -> None:
        self.send_frame(0x1, text.encode("utf-8"))

    def has_data(self, timeout: float) -> bool:
        if self._buf or self.sock.pending() > 0:
            return True
        rlist, _, _ = select.select([self.sock], [], [], timeout)
        return bool(rlist)

    def _read_exact(self, n: int) -> bytes:
        while len(self._buf) < n:
            chunk = self.sock.recv(max(4096, n - len(self._buf)))
            if not chunk:
                raise EOFError("WebSocket closed mid-frame")
            self._buf.extend(chunk)
        out = bytes(self._buf[:n])
        del self._buf[:n]
        return out

    def recv_message(self) -> tuple[int, bytes]:
        """Receive one complete RFC 6455 message, reassembling fragmented frames and echoing Pings."""
        frag_opcode: int | None = None
        frag_chunks: list[bytes] = []

        while True:
            b0, b1 = self._read_exact(2)
            fin = (b0 & 0x80) != 0
            opcode = b0 & 0x0F
            masked = (b1 & 0x80) != 0
            length = b1 & 0x7F
            if length == 126:
                length = struct.unpack("!H", self._read_exact(2))[0]
            elif length == 127:
                length = struct.unpack("!Q", self._read_exact(8))[0]
            if length > MAX_WS_FRAME_BYTES:
                raise RuntimeError(f"WebSocket frame too large ({length} bytes)")
            mask = self._read_exact(4) if masked else b""
            payload = self._read_exact(length)
            if masked:
                payload = bytes(b ^ mask[i & 3] for i, b in enumerate(payload))

            # Control frames may interleave between fragments
            if opcode == 0x8:  # Close
                return 0x8, payload
            if opcode == 0x9:  # Ping -> RFC 6455 §5.5.3 requires echoing exact payload in Pong
                self.send_frame(0xA, payload)
                continue
            if opcode == 0xA:  # Pong
                continue

            if opcode != 0x0:
                if fin:
                    return opcode, payload
                frag_opcode = opcode
                frag_chunks = [payload]
            else:
                if frag_opcode is None:
                    raise RuntimeError("Unexpected WebSocket continuation frame")
                frag_chunks.append(payload)
                if fin:
                    full = b"".join(frag_chunks)
                    op = frag_opcode
                    frag_opcode = None
                    frag_chunks = []
                    return op, full


def record_okx_ws_session(
    out_path: Path,
    *,
    symbol: str = "BTC-USDT",
    duration_sec: float = 30.0,
    tick_scale: int = 10,
    lot_scale: int = 10000,
) -> dict[str, Any]:
    """Stream real tick-by-tick OKX bbo-tbt (10ms L2 BBO) + millisecond trades via RFC 6455 WebSocket."""
    out_path = Path(out_path)
    ctx = ssl.create_default_context()
    raw_sock = socket.create_connection((OKX_WS_HOST, OKX_WS_PORT), timeout=10.0)
    sock = ctx.wrap_socket(raw_sock, server_hostname=OKX_WS_HOST)
    sock.settimeout(10.0)

    events: list[TapeEvent] = []
    seen_trade_ids: set[str] = set()
    frames = 0
    try:
        key = base64.b64encode(os.urandom(16)).decode("ascii")
        expected_accept = base64.b64encode(hashlib.sha1((key + WS_MAGIC_GUID).encode("ascii")).digest()).decode("ascii")
        req = (
            f"GET {OKX_WS_PATH} HTTP/1.1\r\n"
            f"Host: {OKX_WS_HOST}:{OKX_WS_PORT}\r\n"
            "Upgrade: websocket\r\n"
            "Connection: Upgrade\r\n"
            f"Sec-WebSocket-Key: {key}\r\n"
            "Sec-WebSocket-Version: 13\r\n"
            "User-Agent: ApexLOB-Recorder/1.0\r\n\r\n"
        )
        sock.sendall(req.encode("ascii"))

        resp = bytearray()
        while b"\r\n\r\n" not in resp:
            if len(resp) >= MAX_WS_HEADER_BYTES:
                raise RuntimeError("WebSocket handshake header exceeded 64 KiB limit")
            part = sock.recv(4096)
            if not part:
                raise RuntimeError("WebSocket handshake closed prematurely")
            resp.extend(part)
        sep_idx = resp.index(b"\r\n\r\n")
        hdr_bytes = bytes(resp[:sep_idx])
        carryover = bytes(resp[sep_idx + 4 :])
        hdr_text = hdr_bytes.decode("iso-8859-1")
        hdr_lines = hdr_text.split("\r\n")
        status_parts = hdr_lines[0].split(" ", 2) if hdr_lines else []
        if len(status_parts) < 2 or not status_parts[0].upper().startswith("HTTP/1.1") or status_parts[1] != "101":
            raise RuntimeError(f"WebSocket handshake did not return HTTP/1.1 101: {hdr_lines[0] if hdr_lines else ''!r}")
        accept_ok = False
        for line in hdr_lines[1:]:
            if ":" in line:
                k, v = line.split(":", 1)
                if k.strip().lower() == "sec-websocket-accept" and v.strip() == expected_accept:
                    accept_ok = True
                    break
        if not accept_ok:
            raise RuntimeError("WebSocket handshake failed Sec-WebSocket-Accept verification")

        client = _BufferedWsClient(sock, initial_buf=carryover)
        client.send_text(
            json.dumps(
                {
                    "op": "subscribe",
                    "args": [
                        {"channel": "bbo-tbt", "instId": symbol},
                        {"channel": "trades", "instId": symbol},
                    ],
                }
            )
        )

        t_end = time.monotonic() + max(2.0, float(duration_sec))
        while time.monotonic() < t_end:
            rem = max(0.05, min(2.0, t_end - time.monotonic()))
            if not client.has_data(rem):
                try:
                    client.send_text("ping")
                except OSError:
                    break
                continue
            try:
                opcode, payload = client.recv_message()
            except (EOFError, OSError, RuntimeError):
                break
            if opcode == 0x8:
                break
            if opcode != 0x1:
                continue
            txt = payload.decode("utf-8", errors="ignore")
            if txt == "pong":
                continue
            frames += 1
            try:
                msg = json.loads(txt)
                arg = msg.get("arg") or {}
                ch = arg.get("channel")
                data_list = msg.get("data") or []
                if ch == "bbo-tbt":
                    for row in data_list:
                        ts_us = int(row["ts"]) * 1000
                        bids = row.get("bids") or []
                        asks = row.get("asks") or []
                        if bids:
                            px = int(round(float(bids[0][0]) * tick_scale))
                            qty = int(round(float(bids[0][1]) * lot_scale))
                            if px > 0 and qty > 0:
                                events.append(TapeEvent(ts_us, "Q", "B", px, qty))
                        if asks:
                            px = int(round(float(asks[0][0]) * tick_scale))
                            qty = int(round(float(asks[0][1]) * lot_scale))
                            if px > 0 and qty > 0:
                                events.append(TapeEvent(ts_us, "Q", "S", px, qty))
                elif ch == "trades":
                    for t in data_list:
                        tid = str(t.get("tradeId", ""))
                        if tid and tid in seen_trade_ids:
                            continue
                        if tid:
                            seen_trade_ids.add(tid)
                        ts_us = int(t["ts"]) * 1000
                        side = "B" if str(t.get("side", "")).lower() == "buy" else "S"
                        px = int(round(float(t["px"]) * tick_scale))
                        qty = int(round(float(t["sz"]) * lot_scale))
                        if px > 0 and qty > 0:
                            events.append(TapeEvent(ts_us, "T", side, px, qty))
            except (ValueError, KeyError, IndexError, TypeError):
                continue
    finally:
        try:
            sock.close()
        except OSError:
            pass

    stats = _write_events_csv(out_path, events)
    return {
        "out_path": str(out_path),
        "symbol": symbol,
        "frames": frames,
        "tick_scale": tick_scale,
        "lot_scale": lot_scale,
        **stats,
    }
