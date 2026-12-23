# Quant Dev / Trading Interview Cheat Sheet (`ApexLOB`)

Crisp 30-second answers to the exact technical questions Hong Kong prop shops & hedge funds (Jane Street, Citadel, Optiver, IMC, Jump, Goldman, Morgan Stanley) will ask when they see `ApexLOB` on your CV.

---

### 1. Why use a pre-allocated slab pool + intrusive doubly-linked list instead of `std::list<Order>`?
- `std::list` calls `malloc`/`new` per node, scattering orders across heap memory and causing **L1/L2 CPU cache misses** plus allocator lock contention on the hot path.
- Our contiguous `std::vector<OrderNode>` slab with an integer index free-list gives **`O(1)` allocation/deallocation with zero heap allocations** on the hot path and high spatial locality.

### 2. Why integer `int64_t` ticks instead of `double` for prices?
- IEEE-754 floating-point cannot represent `$0.10` or `$0.01` exactly (`0.1 + 0.2 != 0.3`), which breaks map key equality in price levels!
- Fixed-point integer ticks (`$100.05` = `10005`) guarantee exact comparison, fast integer hashing, and deterministic matching.

### 3. How does your `O(1)` cancel work?
- An `unordered_map<uint64_t, int32_t>` maps `order_id -> pool_index` in `O(1)`.
- Each `OrderNode` embeds `prev` and `next` pool indices directly (intrusive list), so unlinking a middle order takes 4 integer writes — no linear scan over the price level!

### 4. Why does `modify()` treat quantity reduction differently from quantity increase?
- That matches real exchange microstructure (NASDAQ ITCH / CME MDP3): **reducing size** keeps your FIFO queue position; **increasing size or changing price** moves you to the back of the queue so traders cannot "reserve" queue priority with 1 share and later inflate it to 10,000.

### 5. How do you guarantee `FOK` (Fill-Or-Kill) atomicity?
- `can_fill_completely()` performs a read-only walk across opposing price levels up to `limit_price_ticks` **before mutating a single node**. If cumulative depth `< qty`, it returns `Cancelled` immediately with zero rollback needed.

### 6. Why build both `OrderBook` (`std::map`) and `FlatOrderBook` (direct array + `<bit>` bitset + `FlatIdIndex`)?
- `OrderBook` (`std::map` + `std::unordered_map`) supports arbitrary unbounded price ranges cleanly as a reference oracle, hitting **8.32M ops/sec (`120.2 ns/op`, `p99.9 1,600 ns`)** on 1,000,000 mixed ops.
- `FlatOrderBook` replaces `std::map` with a **direct-indexed contiguous price array + 64-bit occupancy bitset** scanned via C++20 hardware intrinsics (`std::countr_zero`/`std::countl_zero`) AND replaces `std::unordered_map` with a **zero-malloc open-addressed `FlatIdIndex`** (backward-shift deletion, zero tombstones).
- **Measured result:** **15.33M ops/sec (`65.2 ns/op`)** — **`1.84×` faster throughput** and **`2.0×` lower p99.9 tail latency (`800 ns` vs. `1,600 ns`)**, verified bit-for-bit against `OrderBook` via a **10,000-op randomized differential fuzz test** and exact match on all `356,338` fills in the 1M-op benchmark!

### 7. Why use an `extern "C"` ABI + `ctypes` instead of `pybind11`?
- Zero build-system coupling across Python versions and Windows/Linux toolchains — any recruiter can compile one C++20 file and run the Python lab immediately without installing CMake/pybind11/Visual Studio Build Tools.
- For sub-microsecond research loops, you move the simulation loop itself into C++ (eliminating Python↔C call overhead per tick) while keeping Python for orchestration and analytics.

### 8. Explain Avellaneda-Stoikov in 20 seconds.
- A market maker earns the bid-ask spread but faces **inventory risk** (holding too much stock while price drops).
- Avellaneda-Stoikov shifts the quote midpoint down when long ($r = s - q \gamma \sigma^2 (T - t)$) and widens spread with volatility $\sigma$ and risk aversion $\gamma$, naturally attracting opposing flow to flatten inventory while reducing toxic adverse selection.

### 9. What is "5-Step Adverse Selection Markout"?
- It measures `(fair_price[t+5] - fill_price) * side_sign` right after our passive quote gets filled.
- If markout is deeply negative, informed ("toxic") traders are picking off our stale quotes right before price moves against us.

### 10. Why did your Windows benchmark show `p50 = 100 ns`, and how did you benchmark cleanly?
- Windows `std::chrono::steady_clock` backs onto `QueryPerformanceCounter` (100 ns tick granularity), which quantizes sub-100ns single-op calls to 0 or 100 ns and adds QPC call overhead inside tight loops.
- That's why `bench_lob.cpp` runs **two separate passes** over the identical 1,000,000-op sequence: Pass 1 measures pure uninstrumented wall-clock throughput (**`65.2 ns/op`, `15.33M ops/sec`** on `FlatOrderBook` vs. **`120.2 ns/op`, `8.32M ops/sec`** on `std::map`), and Pass 2 records per-op `p50/p99/p99.9` tail latencies (`100 / 600 / 800 ns` vs. `100 / 700 / 1600 ns`).

### 11. How do you model FIFO queue position and cancel-vs-fill latency races on real exchange L2 data?
- In `latency_sim.hpp`, a discrete-event min-heap separates **market-data propagation (`md_latency_us`)** from **order-entry/cancel delay (`oe_latency_us`)**, and coalesces simultaneous Bid/Ask updates into atomic BBO snapshots so the strategy never sees torn quotes.
- Passive quotes join the **back** of `queue_ahead_lots` (and inherit real top depth via a `behind_bbo` flag if placed deeper than BBO — zero queue-jumping!). Rival maker cancels never cause phantom fills: quotes are swept by BBO only when the opposing side crosses our price (`best_ask <= our_bid`).
- On 1,273 real live OKX BTC-USDT `bbo-tbt` events, increasing RTT from `0 μs` to `500 ms` increased in-flight `CancelLate` race losses from `0` to `32%` of fills and degraded 5-second zero-order-hold markout **1.68×** (`-0.62 bps` → `-1.04 bps`).
