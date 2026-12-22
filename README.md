# ApexLOB — Low-Latency C++20 Limit Order Book & Quantitative Market-Making Lab

A production-style **C++20 price-time priority (FIFO) Limit Order Book matching engine** with a zero-dependency **Python `ctypes` C-ABI bridge**, **Avellaneda-Stoikov (2008) optimal market-making simulator**, **TWAP vs. Market-Sweep execution impact analyzer**, and an **interactive local web terminal**.

---

## Measured Native C++20 Performance (`-O3`, MinGW-w64 / GCC)

Measured on a 500,000-operation mixed exchange workload (**55% Limit / 30% Cancel / 15% IOC Cross**, pre-generated outside the timed loop):

| Metric | Measured Result | Engineering Design |
| :--- | ---: | :--- |
| **Sustained Throughput** | **~9.98M ops/sec** | Pre-allocated contiguous slab pool (`std::vector<OrderNode>`) |
| **Mean / p50 Latency** | **~100 ns** *(100 ns QPC tick)* | Zero `new`/`delete` allocations on hot matching path |
| **Tail Latency (p99 / p99.9)** | **200 ns / 600 ns** | Intrusive doubly-linked FIFO queues + hash index |
| **Fills Executed / Volume** | **145,385 fills / 1.89M sh** | Fixed-point `int64_t` integer ticks (zero float drift) |

*(Note: On Windows, `std::chrono::steady_clock` uses QPC with 100 ns granularity, so single-operation percentiles quantize to 100 ns multiples; average latency across 500,000 operations is `0.0501 s / 500,000 = 100.2 ns/op`.)*

---

## Core Architecture & Complexity

```mermaid
flowchart LR
    UI["Interactive Web Terminal<br/>(HTML/CSS/SVG + Loopback API)"] --> PY["Python Quant Lab<br/>(Avellaneda-Stoikov, TWAP, ctypes)"]
    PY --> ABI["extern 'C' C-ABI<br/>(lob_engine.dll / .so)"]
    ABI --> BOOK["C++20 OrderBook Engine<br/>(Bids/Asks Maps + Hash Index + Slab Pool)"]
```

| Operation | Complexity | Implementation Detail |
| :--- | :--- | :--- |
| **Add Passive Limit** | `O(log M)` | `O(1)` slab allocation + `O(1)` intrusive tail append (`M` = active price levels) |
| **Cancel by Order ID** | **`O(1)`** *(amortized)* | Hash lookup (`order_id -> pool_idx`) + `O(1)` intrusive doubly-linked unlink |
| **Modify (Reduce Qty)** | **`O(1)`** | In-place quantity reduction **preserving FIFO queue priority** (NASDAQ ITCH rule) |
| **Modify (Price / Increase Qty)** | `O(log M)` | Cancel + re-insert at back of queue (loses time priority) |
| **FOK (Fill-Or-Kill)** | `O(K)` | Atomic pre-scan of fillable depth before mutating a single resting order |
| **Post-Only (Maker)** | `O(1)` | Rejects immediately if price crosses best opposing quote |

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

---

## Quick Start

### Windows (PowerShell + MinGW `g++`)
```powershell
cd S:\Gemini\apex_lob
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

### CLI Benchmarks
```powershell
$env:PYTHONPATH="python"; python -m apex_lob sim-mm --steps 600 --gamma 0.08 --toxic 0.14
$env:PYTHONPATH="python"; python -m apex_lob sim-exec --qty 400 --slices 20
```
