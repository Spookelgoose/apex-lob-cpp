"""Zero-dependency ctypes bridge to the compiled C++20 Limit Order Book engine."""

from __future__ import annotations

import ctypes
import sys
from dataclasses import dataclass
from enum import IntEnum
from pathlib import Path
from typing import Optional

TICK_SIZE = 0.01  # $0.01 per integer tick


class Side(IntEnum):
    BUY = 0
    SELL = 1


class OrderType(IntEnum):
    LIMIT = 0
    MARKET = 1
    IOC = 2
    FOK = 3
    POST_ONLY = 4


class OrderStatus(IntEnum):
    ACCEPTED = 0
    PARTIALLY_FILLED = 1
    FILLED = 2
    CANCELLED = 3
    REJECTED = 4


class _COrderResult(ctypes.Structure):
    _fields_ = [
        ("status", ctypes.c_uint8),
        ("order_id", ctypes.c_uint64),
        ("filled_qty", ctypes.c_int64),
        ("remaining_qty", ctypes.c_int64),
        ("avg_fill_price_ticks_x100", ctypes.c_int64),
        ("fill_count", ctypes.c_uint32),
    ]


class _CPriceLevel(ctypes.Structure):
    _fields_ = [
        ("price_ticks", ctypes.c_int64),
        ("total_qty", ctypes.c_int64),
        ("order_count", ctypes.c_uint32),
    ]


class _CFillEvent(ctypes.Structure):
    _fields_ = [
        ("seq_no", ctypes.c_uint64),
        ("maker_order_id", ctypes.c_uint64),
        ("taker_order_id", ctypes.c_uint64),
        ("price_ticks", ctypes.c_int64),
        ("qty", ctypes.c_int64),
        ("aggressor_side", ctypes.c_uint8),
    ]


class _CBookStats(ctypes.Structure):
    _fields_ = [
        ("total_orders_submitted", ctypes.c_uint64),
        ("total_cancels", ctypes.c_uint64),
        ("total_modifies", ctypes.c_uint64),
        ("total_fills", ctypes.c_uint64),
        ("total_volume", ctypes.c_uint64),
        ("active_orders", ctypes.c_uint64),
        ("best_bid_ticks", ctypes.c_int64),
        ("best_ask_ticks", ctypes.c_int64),
        ("last_trade_ticks", ctypes.c_int64),
        ("order_book_imbalance", ctypes.c_double),
    ]


@dataclass(frozen=True)
class OrderResult:
    status: OrderStatus
    order_id: int
    filled_qty: int
    remaining_qty: int
    avg_fill_price: float
    fill_count: int


@dataclass(frozen=True)
class PriceLevel:
    price_ticks: int
    price: float
    total_qty: int
    order_count: int


@dataclass(frozen=True)
class FillEvent:
    seq_no: int
    maker_order_id: int
    taker_order_id: int
    price_ticks: int
    price: float
    qty: int
    aggressor_side: Side


@dataclass(frozen=True)
class BookStats:
    total_orders_submitted: int
    total_cancels: int
    total_modifies: int
    total_fills: int
    total_volume: int
    active_orders: int
    best_bid_ticks: int
    best_ask_ticks: int
    last_trade_ticks: int
    order_book_imbalance: float

    @property
    def best_bid(self) -> float:
        return round(self.best_bid_ticks * TICK_SIZE, 2)

    @property
    def best_ask(self) -> float:
        return round(self.best_ask_ticks * TICK_SIZE, 2)

    @property
    def spread_ticks(self) -> int:
        if self.best_bid_ticks > 0 and self.best_ask_ticks > 0:
            return self.best_ask_ticks - self.best_bid_ticks
        return 0

    @property
    def mid_ticks(self) -> float:
        if self.best_bid_ticks > 0 and self.best_ask_ticks > 0:
            return 0.5 * (self.best_bid_ticks + self.best_ask_ticks)
        return float(self.last_trade_ticks) if self.last_trade_ticks > 0 else 0.0


def _default_lib_path() -> Path:
    root = Path(__file__).resolve().parents[2]
    build_dir = root / "build"
    if sys.platform == "win32":
        return build_dir / "lob_engine.dll"
    if sys.platform == "darwin":
        return build_dir / "liblob_engine.dylib"
    return build_dir / "liblob_engine.so"


_LIB_CACHE: Optional[ctypes.CDLL] = None


def _load_library(lib_path: Optional[Path] = None) -> ctypes.CDLL:
    global _LIB_CACHE
    if _LIB_CACHE is not None and lib_path is None:
        return _LIB_CACHE

    target = lib_path or _default_lib_path()
    if not target.exists():
        raise FileNotFoundError(
            f"Compiled C++20 shared library not found at {target}. Run .\\build.ps1 (Windows) or `make` (Linux/macOS)."
        )

    lib = ctypes.CDLL(str(target))
    lib.lob_create.argtypes = [ctypes.c_uint32]
    lib.lob_create.restype = ctypes.c_void_p

    lib.lob_destroy.argtypes = [ctypes.c_void_p]
    lib.lob_destroy.restype = None

    lib.lob_reset.argtypes = [ctypes.c_void_p]
    lib.lob_reset.restype = None

    lib.lob_set_record_fills.argtypes = [ctypes.c_void_p, ctypes.c_uint8]
    lib.lob_set_record_fills.restype = None

    lib.lob_submit.argtypes = [
        ctypes.c_void_p,
        ctypes.c_uint64,
        ctypes.c_uint8,
        ctypes.c_uint8,
        ctypes.c_int64,
        ctypes.c_int64,
    ]
    lib.lob_submit.restype = _COrderResult

    lib.lob_cancel.argtypes = [ctypes.c_void_p, ctypes.c_uint64]
    lib.lob_cancel.restype = ctypes.c_uint8

    lib.lob_modify.argtypes = [ctypes.c_void_p, ctypes.c_uint64, ctypes.c_int64, ctypes.c_int64]
    lib.lob_modify.restype = _COrderResult

    lib.lob_get_stats.argtypes = [ctypes.c_void_p]
    lib.lob_get_stats.restype = _CBookStats

    lib.lob_get_depth.argtypes = [
        ctypes.c_void_p,
        ctypes.c_uint8,
        ctypes.c_uint32,
        ctypes.POINTER(_CPriceLevel),
    ]
    lib.lob_get_depth.restype = ctypes.c_uint32

    lib.lob_pop_fills.argtypes = [
        ctypes.c_void_p,
        ctypes.c_uint32,
        ctypes.POINTER(_CFillEvent),
    ]
    lib.lob_pop_fills.restype = ctypes.c_uint32

    if lib_path is None:
        _LIB_CACHE = lib
    return lib


_MAX_POOL_CAP = (1 << 30) - 1
_MAX_UINT64 = (1 << 64) - 1
_MIN_INT64 = -(1 << 63)
_MAX_INT64 = (1 << 63) - 1
_MAX_BATCH = 16384


def _check_uint64(val: int, name: str) -> int:
    if isinstance(val, bool) or not isinstance(val, int) or not (0 <= val <= _MAX_UINT64):
        raise ValueError(f"{name} must be an integer in [0, 2^64-1]")
    return val


def _check_int64(val: int, name: str) -> int:
    if isinstance(val, bool) or not isinstance(val, int) or not (_MIN_INT64 <= val <= _MAX_INT64):
        raise ValueError(f"{name} must be an integer in [-2^63, 2^63-1]")
    return val


def _check_batch_limit(val: int, name: str) -> int:
    if isinstance(val, bool) or not isinstance(val, int) or not (1 <= val <= _MAX_BATCH):
        raise ValueError(f"{name} must be an integer in [1, {_MAX_BATCH}]")
    return val


class CppOrderBook:
    """Python wrapper around the native C++20 slab-allocated Limit Order Book."""

    def __init__(self, pool_capacity: int = 65536, lib_path: Optional[Path] = None) -> None:
        if isinstance(pool_capacity, bool) or not isinstance(pool_capacity, int) or not (1 <= pool_capacity <= _MAX_POOL_CAP):
            raise ValueError(f"pool_capacity must be an integer in [1, {_MAX_POOL_CAP}]")
        self._lib = _load_library(lib_path)
        self._handle = self._lib.lob_create(pool_capacity)
        if not self._handle:
            raise RuntimeError("Failed to allocate native C++20 OrderBook handle")

    def _require_handle(self) -> int:
        if not getattr(self, "_handle", None):
            raise RuntimeError("CppOrderBook handle is closed")
        return self._handle

    def close(self) -> None:
        if getattr(self, "_handle", None):
            self._lib.lob_destroy(self._handle)
            self._handle = None

    def __enter__(self) -> "CppOrderBook":
        return self

    def __exit__(self, exc_type: object, exc: object, tb: object) -> None:
        self.close()

    def __del__(self) -> None:
        try:
            self.close()
        except Exception:
            pass

    def reset(self) -> None:
        self._lib.lob_reset(self._require_handle())

    def set_record_fills(self, enabled: bool) -> None:
        self._lib.lob_set_record_fills(self._require_handle(), 1 if enabled else 0)

    def submit(
        self,
        order_id: int,
        side: Side,
        order_type: OrderType,
        price_ticks: int,
        qty: int,
    ) -> OrderResult:
        h = self._require_handle()
        if isinstance(side, bool):
            raise ValueError("side must be a valid Side enum value")
        if isinstance(order_type, bool):
            raise ValueError("order_type must be a valid OrderType enum value")
        side_enum = Side(side)
        order_type_enum = OrderType(order_type)
        raw = self._lib.lob_submit(
            h,
            _check_uint64(order_id, "order_id"),
            int(side_enum),
            int(order_type_enum),
            _check_int64(price_ticks, "price_ticks"),
            _check_int64(qty, "qty"),
        )
        return OrderResult(
            status=OrderStatus(raw.status),
            order_id=int(raw.order_id),
            filled_qty=int(raw.filled_qty),
            remaining_qty=int(raw.remaining_qty),
            avg_fill_price=round((raw.avg_fill_price_ticks_x100 / 100.0) * TICK_SIZE, 4),
            fill_count=int(raw.fill_count),
        )

    def cancel(self, order_id: int) -> bool:
        return bool(self._lib.lob_cancel(self._require_handle(), _check_uint64(order_id, "order_id")))

    def modify(self, order_id: int, new_price_ticks: int, new_qty: int) -> OrderResult:
        raw = self._lib.lob_modify(
            self._require_handle(),
            _check_uint64(order_id, "order_id"),
            _check_int64(new_price_ticks, "new_price_ticks"),
            _check_int64(new_qty, "new_qty"),
        )
        return OrderResult(
            status=OrderStatus(raw.status),
            order_id=int(raw.order_id),
            filled_qty=int(raw.filled_qty),
            remaining_qty=int(raw.remaining_qty),
            avg_fill_price=round((raw.avg_fill_price_ticks_x100 / 100.0) * TICK_SIZE, 4),
            fill_count=int(raw.fill_count),
        )

    def stats(self) -> BookStats:
        s = self._lib.lob_get_stats(self._require_handle())
        return BookStats(
            total_orders_submitted=int(s.total_orders_submitted),
            total_cancels=int(s.total_cancels),
            total_modifies=int(s.total_modifies),
            total_fills=int(s.total_fills),
            total_volume=int(s.total_volume),
            active_orders=int(s.active_orders),
            best_bid_ticks=int(s.best_bid_ticks),
            best_ask_ticks=int(s.best_ask_ticks),
            last_trade_ticks=int(s.last_trade_ticks),
            order_book_imbalance=round(float(s.order_book_imbalance), 4),
        )

    def get_depth(self, max_levels: int = 10) -> tuple[list[PriceLevel], list[PriceLevel]]:
        h = self._require_handle()
        limit = _check_batch_limit(max_levels, "max_levels")
        buf_b = (_CPriceLevel * limit)()
        buf_a = (_CPriceLevel * limit)()
        nb = self._lib.lob_get_depth(h, 0, limit, buf_b)
        na = self._lib.lob_get_depth(h, 1, limit, buf_a)
        bids = [
            PriceLevel(
                price_ticks=int(buf_b[i].price_ticks),
                price=round(int(buf_b[i].price_ticks) * TICK_SIZE, 2),
                total_qty=int(buf_b[i].total_qty),
                order_count=int(buf_b[i].order_count),
            )
            for i in range(nb)
        ]
        asks = [
            PriceLevel(
                price_ticks=int(buf_a[i].price_ticks),
                price=round(int(buf_a[i].price_ticks) * TICK_SIZE, 2),
                total_qty=int(buf_a[i].total_qty),
                order_count=int(buf_a[i].order_count),
            )
            for i in range(na)
        ]
        return bids, asks

    def pop_fills(self, max_fills: int = 256) -> list[FillEvent]:
        h = self._require_handle()
        limit = _check_batch_limit(max_fills, "max_fills")
        buf = (_CFillEvent * limit)()
        n = self._lib.lob_pop_fills(h, limit, buf)
        return [
            FillEvent(
                seq_no=int(buf[i].seq_no),
                maker_order_id=int(buf[i].maker_order_id),
                taker_order_id=int(buf[i].taker_order_id),
                price_ticks=int(buf[i].price_ticks),
                price=round(int(buf[i].price_ticks) * TICK_SIZE, 2),
                qty=int(buf[i].qty),
                aggressor_side=Side(buf[i].aggressor_side),
            )
            for i in range(n)
        ]
