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

### 6. Why did you use `std::map` for price levels, and how would you optimize it further for production?
- `std::map` keeps levels sorted cleanly in `O(log M)` where `M` (active price levels) is small (~20–200).
- **Production HFT upgrade (great follow-up answer!):** Replace `std::map` with a **direct-indexed flat price array** around the mid-price (or a **flat sorted `std::vector`** / bitset-indexed ring buffer) to turn top-of-book lookup and level access into **`O(1)` cache-line reads** with zero pointer chasing, and replace `std::unordered_map` with an open-addressed flat hash table (`robin_hood` / SwissTable).

### 7. Why use an `extern "C"` ABI + `ctypes` instead of `pybind11`?
- Zero build-system coupling across Python versions and Windows/Linux toolchains — any recruiter can compile one C++20 file and run the Python lab immediately without installing CMake/pybind11/Visual Studio Build Tools.
- For sub-microsecond research loops, you move the simulation loop itself into C++ (eliminating Python↔C call overhead per tick) while keeping Python for orchestration and analytics.

### 8. Explain Avellaneda-Stoikov in 20 seconds.
- A market maker earns the bid-ask spread but faces **inventory risk** (holding too much stock while price drops).
- Avellaneda-Stoikov shifts the quote midpoint down when long ($r = s - q \gamma \sigma^2 (T - t)$) and widens spread with volatility $\sigma$ and risk aversion $\gamma$, naturally attracting opposing flow to flatten inventory while reducing toxic adverse selection.

### 9. What is "5-Step Adverse Selection Markout"?
- It measures `(fair_price[t+5] - fill_price) * side_sign` right after our passive quote gets filled.
- If markout is deeply negative, informed ("toxic") traders are picking off our stale quotes right before price moves against us.

### 10. Why did your Windows benchmark show `p50 = 100 ns`?
- Because Windows `std::chrono::steady_clock` backs onto `QueryPerformanceCounter` (100 ns resolution), quantizing sub-100ns calls to 0 or 100 ns. That's why we also measure total elapsed wall-clock over 500,000 ops (`0.0501s` → `100.2 ns/op` mean, `~9.98M ops/sec`).
