# ApexLOB — Low-Latency C++20 Limit Order Book & Quantitative Market-Making Lab

[![ApexLOB CI](https://github.com/Spookelgoose/apex-lob-cpp/actions/workflows/ci.yml/badge.svg)](https://github.com/Spookelgoose/apex-lob-cpp/actions/workflows/ci.yml)
&nbsp; [**Live Interactive GitHub Pages Showcase →**](https://spookelgoose.github.io/apex-lob-cpp/)

A production-style **C++20 price-time priority (FIFO) Limit Order Book** featuring **two verified matching engines** (`OrderBook` with `std::map` and `FlatOrderBook` with an `O(1)` direct-indexed price array, C++20 `<bit>` occupancy bitset, and zero-malloc open-addressed `FlatIdIndex`), a zero-dependency **Python `ctypes` C-ABI bridge**, a **causal Avellaneda-Stoikov (2008) market-making lab**, a **TWAP vs. Market-Sweep execution impact analyzer**, and an **interactive local web terminal**.

---

## Measured Native C++20 Performance (`-O3`, MinGW-w64 / GCC)

Head-to-head benchmark on **1,000,000 pre-generated mixed exchange operations** (**55% Limit / 30% Cancel / 15% IOC Cross**, `262,144` initial slab/table slots for both engines, `356,338` fills / `4,627,980` volume / `100,082` active resting orders — **100% exact match**):

| Engine Architecture | Pure Throughput | Mean Latency | p50 / p99 / p99.9 | Speedup vs. `std::map` |
| :--- | ---: | ---: | ---: | ---: |
| **`OrderBook`** (`std::map` + `std::unordered_map` + slab pool) | **8.32M ops/sec** | **120.2 ns/op** | `100 / 700 / 1600 ns` | `1.00×` (baseline) |
| **`FlatOrderBook`** (`O(1)` array + `<bit>` bitset + `FlatIdIndex` + slab pool) | **15.33M ops/sec** | **65.2 ns/op** | **`100 / 600 / 800 ns`** | **`1.84×` (`2.0×` lower p99.9)** |

- **Differential Fuzz Verified:** A **10,000-operation randomized differential fuzz test** (`Limit`, `PostOnly`, `IOC`, `FOK`, `Market`, `Cancel`, and `Modify`) asserts bit-for-bit equivalence between `OrderBook` and `FlatOrderBook` on every single step (status, fills, VWAP ticks, top-of-book, active counts, cancels, and modifies).
- *(Note: Throughput and mean latency are measured in a pure hot loop without per-op clock overhead; per-op percentiles are measured in a separate `steady_clock` pass. On Windows, `steady_clock` uses 100 ns QPC ticks, so single-op percentiles quantize to 100 ns multiples.)*

---

## Core Architecture & Complexity

```mermaid
flowchart LR
    UI["Interactive Web Terminal<br/>(HTML/CSS/SVG + Loopback API)"] --> PY["Python Quant Lab<br/>(Avellaneda-Stoikov, TWAP, ctypes)"]
    PY --> ABI["extern 'C' C-ABI<br/>(lob_engine.dll / .so)"]
    ABI --> BOOK["C++20 Matching Engines<br/>(OrderBook std::map + FlatOrderBook O(1) Array &amp; &lt;bit&gt; Bitset)"]
```

| Operation | `OrderBook` (`std::map`) | `FlatOrderBook` (HFT Path) | Implementation Detail |
| :--- | :--- | :--- | :--- |
| **Add Passive Limit** | `O(log M)` | **`O(1)`** | Direct tick-index into contiguous `PriceLevel[]` + `O(1)` slab & `FlatIdIndex` insert |
| **Next Best Level Scan** | `O(1)` amortized | **`O(1)` hardware scan** | 64-bit occupancy bitset scanned with C++20 `std::countr_zero` / `std::countl_zero` |
| **Cancel by Order ID** | `O(1)` amortized | **`O(1)` zero-malloc** | Open-addressed `FlatIdIndex` (backward-shift delete, no tombstones) + intrusive DLL unlink |
| **Modify (Reduce Qty)** | **`O(1)`** | **`O(1)`** | In-place quantity reduction **preserving FIFO queue priority** (NASDAQ ITCH rule) |
| **Modify (Price / Increase Qty)** | `O(log M)` | **`O(1)`** | Cancel + re-insert at back of queue (loses time priority) |
| **FOK (Fill-Or-Kill)** | `O(K)` | `O(K)` | Atomic pre-scan of fillable depth before mutating a single resting order |
| **Post-Only (Maker)** | `O(1)` | `O(1)` | Rejects immediately if price crosses best opposing quote |

---

## Quantitative Microstructure Models

### 1. Avellaneda-Stoikov (2008) Optimal Market Maker vs. Naive Symmetric MM
Instead of quoting symmetrically around mid-price (which suffers severe inventory drift and toxic adverse selection), Avellaneda-Stoikov skews quotes around the **reservation price**:

$$r(s, q, t) = s - q \gamma \sigma^2 (T - t)$$

with optimal spread:

$$\delta = \gamma \sigma^2 (T - t) + \frac{2}{\gamma} \ln\!\left(1 + \frac{\gamma}{\kappa}\right)$$

Both strategies submit real `POST_ONLY` orders and `O(1)` cancels into the compiled C++20 engine under identical seeded Poisson + informed toxic jump order flow, reporting **Mark-to-Market PnL, Sharpe, Max Drawdown, Inventory RMS, and 5-Step Post-Fill Adverse Selection Markout**.

### 2. Implementation Shortfall (`TWAP` vs. `Market Sweep`)
Measures exact execution slippage in basis points when executing a large institutional parent order against the C++20 L2 order book (`Market Sweep` walking deep up the ask ladder vs. `TWAP` slicing).

### 3. Real Exchange L2 Tick Replay & Network Latency-Race Lab (`v1.0.0`)
Includes a zero-dependency stdlib **RFC 6455 WebSocket** recorder (`python -m apex_lob record --mode ws`) streaming live OKX `bbo-tbt` (10 ms BBO) + millisecond trades, and an event-driven C++20 simulator (`cpp/include/apex_lob/latency_sim.hpp`) with strictly separate market-data (`md_latency_us`) and order-entry (`oe_latency_us`) delays, exact FIFO `queue_ahead_lots` + behind-BBO queue inheritance, crossing-only fill invariants (zero phantom fills on rival cancels), and zero-order-hold 5-second post-fill markout.

Measured across **1,273 live OKX BTC-USDT tick-by-tick events** (`1,186 bbo-tbt quotes + 87 millisecond trades`, `data/okx_btc_usdt_l2_sample.csv`) using **Avellaneda-Stoikov passive quoting (`gamma = 0.004`, `half_spread = 3 ticks`)**:

| One-Way / RTT | Latency Regime | Fills | PO Rejects | Cancel-Too-Late | 5s Markout (bps) | MtM PnL ($) |
| :--- | :--- | ---: | ---: | ---: | ---: | ---: |
| `0 μs / 0 μs` | Ideal Zero-Latency | `56` | **`0`** | **`0`** | `-0.62 bps` | `-$2.49` |
| `500 μs / 1 ms` | Exchange Cross-Connect | `56` | **`0`** | `1` | `-0.62 bps` | `-$2.52` |
| `5 ms / 10 ms` | Regional Fiber | `47` | `18` | `7` | `-0.53 bps` | `-$0.72` |
| `25 ms / 50 ms` | Cloud VM | `44` | `17` | `7` | `-0.54 bps` | `-$0.28` |
| `100 ms / 200 ms` | Cross-Region Cloud | `30` | `20` | `4` | `-0.62 bps` | `+$0.44` |
| `250 ms / 500 ms` | Retail API | `22` | `16` | `6` | **`-0.77 bps`** *(1.24× worse)* | `+$0.31` |

*Microstructure takeaway:* On this 44.8-second live BTC-USDT tape, Avellaneda-Stoikov passive quoting (`gamma = 0.004`, `half_spread = 3 ticks`) exhibits `-0.62 bps` Glosten-Milgrom adverse selection even at `0 μs` (with **`0` PostOnly rejects and `0` Cancel-Too-Late races** once same-timestamp strategy notifications coalesce cleanly). Raising RTT to `500 ms` cuts passive fill participation by 61% (`56 → 22`), triggers `16–20` stale PostOnly rejects and `4–7` Cancel-Too-Late races across `10–500 ms` RTT, and degrades 5-second markout to `-0.77 bps` (`1.24×` worse); short-horizon MtM PnL flips slightly positive (`+$0.31`) at high latency only because fewer fills reduce exposure to the directional drift in this 45s sample.

---

## Quick Start

### Windows (PowerShell + MinGW `g++`)
```powershell
.\build.ps1
.\build\lob_tests.exe
.\build\lob_bench.exe
$env:PYTHONPATH="python"; python -m unittest discover -s python/tests -v
.\start_demo.ps1   # Opens http://127.0.0.1:8790/
```

### Linux / macOS
```bash
make test
make bench
PYTHONPATH=python python3 -m apex_lob serve --open
```

### CLI Benchmarks & Real Exchange Tick Replay
```powershell
.\build\lob_replay.exe data/okx_btc_usdt_l2_sample.csv
$env:PYTHONPATH="python"; python -m apex_lob record --mode ws --symbol BTC-USDT --duration 30 --out data/live_capture.csv
$env:PYTHONPATH="python"; python -m apex_lob sim-mm --steps 600 --gamma 0.08 --toxic 0.14
$env:PYTHONPATH="python"; python -m apex_lob sim-exec --qty 400 --slices 20
```
