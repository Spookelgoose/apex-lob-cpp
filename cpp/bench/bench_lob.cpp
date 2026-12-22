#include <algorithm>
#include <chrono>
#include <cstdint>
#include <iomanip>
#include <iostream>
#include <random>
#include <vector>

#include "apex_lob/order_book.hpp"

using namespace apex_lob;

struct BenchOp {
    uint8_t kind;  // 0 = limit, 1 = cancel, 2 = ioc/cross
    uint64_t order_id;
    Side side;
    int64_t price_ticks;
    int64_t qty;
};

int main() {
    constexpr size_t kNumOps = 500000;
    std::mt19937_64 rng(42);
    std::uniform_int_distribution<int> kind_dist(0, 99);
    std::uniform_int_distribution<int> offset_dist(-12, 12);
    std::uniform_int_distribution<int64_t> qty_dist(1, 50);

    // Pre-generate deterministic workload so RNG cost is excluded from matching engine timing
    std::vector<BenchOp> ops;
    ops.reserve(kNumOps);
    std::vector<uint64_t> live_ids;
    live_ids.reserve(kNumOps);

    int64_t mid = 10000;
    uint64_t next_id = 1;
    for (size_t i = 0; i < kNumOps; ++i) {
        if (i % 500 == 0) {
            mid += (rng() % 3) - 1;
        }
        int r = kind_dist(rng);
        if (r < 55 || live_ids.empty()) {
            Side s = (rng() & 1) ? Side::Sell : Side::Buy;
            int64_t px = (s == Side::Buy) ? (mid - 1 - (rng() % 10)) : (mid + 1 + (rng() % 10));
            uint64_t oid = next_id++;
            ops.push_back(BenchOp{0, oid, s, px, qty_dist(rng)});
            live_ids.push_back(oid);
        } else if (r < 85) {
            size_t pick = rng() % live_ids.size();
            uint64_t oid = live_ids[pick];
            live_ids[pick] = live_ids.back();
            live_ids.pop_back();
            ops.push_back(BenchOp{1, oid, Side::Buy, 0, 0});
        } else {
            Side s = (rng() & 1) ? Side::Sell : Side::Buy;
            int64_t px = mid + offset_dist(rng);
            ops.push_back(BenchOp{2, next_id++, s, px, qty_dist(rng)});
        }
    }

    OrderBook book(kNumOps);
    book.set_record_fills(false);  // Hot-path benchmark (no fill vector history copies)

    // Warmup
    for (uint64_t i = 1; i <= 200; ++i) {
        book.submit(90000000ULL + i, (i & 1) ? Side::Buy : Side::Sell, OrderType::Limit,
                    (i & 1) ? (mid - 1 - static_cast<int64_t>(i % 10)) : (mid + 1 + static_cast<int64_t>(i % 10)), 25);
    }

    std::vector<int64_t> latencies_ns;
    latencies_ns.reserve(kNumOps);

    const auto t_total_start = std::chrono::steady_clock::now();
    for (const auto& op : ops) {
        const auto t0 = std::chrono::steady_clock::now();
        if (op.kind == 0) {
            book.submit(op.order_id, op.side, OrderType::Limit, op.price_ticks, op.qty);
        } else if (op.kind == 1) {
            book.cancel(op.order_id);
        } else {
            book.submit(op.order_id, op.side, OrderType::IOC, op.price_ticks, op.qty);
        }
        const auto t1 = std::chrono::steady_clock::now();
        latencies_ns.push_back(std::chrono::duration_cast<std::chrono::nanoseconds>(t1 - t0).count());
    }
    const auto t_total_end = std::chrono::steady_clock::now();

    const double total_sec = std::chrono::duration<double>(t_total_end - t_total_start).count();
    const double throughput = static_cast<double>(kNumOps) / total_sec;

    std::sort(latencies_ns.begin(), latencies_ns.end());
    auto pct = [&](double p) -> int64_t {
        size_t idx = static_cast<size_t>(p * static_cast<double>(latencies_ns.size() - 1));
        return latencies_ns[idx];
    };

    const auto st = book.stats();
    std::cout << "=== ApexLOB C++20 Matching Engine Benchmark ===\n";
    std::cout << "Operations   : " << kNumOps << " mixed (55% Limit, 30% Cancel, 15% IOC Cross)\n";
    std::cout << "Elapsed      : " << std::fixed << std::setprecision(4) << total_sec << " s\n";
    std::cout << "Throughput   : " << std::fixed << std::setprecision(0) << throughput << " ops/sec\n";
    std::cout << "Latency p50  : " << pct(0.50) << " ns\n";
    std::cout << "Latency p90  : " << pct(0.90) << " ns\n";
    std::cout << "Latency p99  : " << pct(0.99) << " ns\n";
    std::cout << "Latency p99.9: " << pct(0.999) << " ns\n";
    std::cout << "Total Fills  : " << st.total_fills << " | Volume: " << st.total_volume
              << " | Active Resting: " << st.active_orders << "\n";
    return 0;
}
