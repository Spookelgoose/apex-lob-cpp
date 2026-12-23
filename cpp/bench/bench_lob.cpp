#include <algorithm>
#include <chrono>
#include <cstdint>
#include <iomanip>
#include <iostream>
#include <random>
#include <string>
#include <vector>

#include "apex_lob/flat_order_book.hpp"
#include "apex_lob/order_book.hpp"

using namespace apex_lob;

struct BenchOp {
    uint8_t kind;  // 0 = limit, 1 = cancel, 2 = ioc/cross
    uint64_t order_id;
    Side side;
    int64_t price_ticks;
    int64_t qty;
};

struct BenchSummary {
    double pure_elapsed_sec;
    double pure_throughput_ops_sec;
    double pure_mean_ns;
    int64_t p50_ns;
    int64_t p99_ns;
    int64_t p999_ns;
    BookStats stats;
};

template <typename BookT>
static void seed_book(BookT& book, int64_t init_mid) {
    book.reset();
    book.set_record_fills(false);
    for (uint64_t i = 1; i <= 200; ++i) {
        book.submit(
            90000000ULL + i,
            (i & 1) ? Side::Buy : Side::Sell,
            OrderType::Limit,
            (i & 1) ? (init_mid - 1 - static_cast<int64_t>(i % 10)) : (init_mid + 1 + static_cast<int64_t>(i % 10)),
            25
        );
    }
}

template <typename BookT>
static BenchSummary run_bench(const std::string& label, BookT& book, const std::vector<BenchOp>& ops, int64_t init_mid) {
    volatile uint64_t sink = 0;

    // Warmup pass: populate instruction/data caches and branch predictors
    seed_book(book, init_mid);
    const size_t warmup_n = std::min<size_t>(ops.size(), 50000);
    for (size_t i = 0; i < warmup_n; ++i) {
        const auto& op = ops[i];
        if (op.kind == 0) {
            sink += static_cast<uint64_t>(book.submit(op.order_id, op.side, OrderType::Limit, op.price_ticks, op.qty).filled_qty);
        } else if (op.kind == 1) {
            sink += book.cancel(op.order_id) ? 1ULL : 0ULL;
        } else {
            sink += static_cast<uint64_t>(book.submit(op.order_id, op.side, OrderType::IOC, op.price_ticks, op.qty).filled_qty);
        }
    }

    // Pass 1: Pure throughput (no per-op clock calls polluting the hot loop)
    seed_book(book, init_mid);
    const auto t_pure_start = std::chrono::steady_clock::now();
    for (const auto& op : ops) {
        if (op.kind == 0) {
            sink += static_cast<uint64_t>(book.submit(op.order_id, op.side, OrderType::Limit, op.price_ticks, op.qty).filled_qty);
        } else if (op.kind == 1) {
            sink += book.cancel(op.order_id) ? 1ULL : 0ULL;
        } else {
            sink += static_cast<uint64_t>(book.submit(op.order_id, op.side, OrderType::IOC, op.price_ticks, op.qty).filled_qty);
        }
    }
    const auto t_pure_end = std::chrono::steady_clock::now();
    const BookStats final_stats = book.stats();

    const double pure_sec = std::chrono::duration<double>(t_pure_end - t_pure_start).count();
    const double pure_throughput = static_cast<double>(ops.size()) / pure_sec;
    const double pure_mean_ns = (pure_sec / static_cast<double>(ops.size())) * 1e9;

    // Pass 2: Per-operation latency distribution (sampled via steady_clock)
    seed_book(book, init_mid);
    std::vector<int64_t> latencies_ns;
    latencies_ns.reserve(ops.size());
    for (const auto& op : ops) {
        const auto t0 = std::chrono::steady_clock::now();
        if (op.kind == 0) {
            sink += static_cast<uint64_t>(book.submit(op.order_id, op.side, OrderType::Limit, op.price_ticks, op.qty).filled_qty);
        } else if (op.kind == 1) {
            sink += book.cancel(op.order_id) ? 1ULL : 0ULL;
        } else {
            sink += static_cast<uint64_t>(book.submit(op.order_id, op.side, OrderType::IOC, op.price_ticks, op.qty).filled_qty);
        }
        const auto t1 = std::chrono::steady_clock::now();
        latencies_ns.push_back(std::chrono::duration_cast<std::chrono::nanoseconds>(t1 - t0).count());
    }
    (void)sink;

    std::sort(latencies_ns.begin(), latencies_ns.end());
    auto pct = [&](double p) -> int64_t {
        size_t idx = static_cast<size_t>(p * static_cast<double>(latencies_ns.size() - 1));
        return latencies_ns[idx];
    };

    BenchSummary out{pure_sec, pure_throughput, pure_mean_ns, pct(0.50), pct(0.99), pct(0.999), final_stats};
    std::cout << "[" << label << "]\n";
    std::cout << "  Pure Elapsed : " << std::fixed << std::setprecision(4) << out.pure_elapsed_sec << " s\n";
    std::cout << "  Throughput   : " << std::fixed << std::setprecision(0) << out.pure_throughput_ops_sec << " ops/sec\n";
    std::cout << "  Mean Latency : " << std::fixed << std::setprecision(1) << out.pure_mean_ns << " ns/op\n";
    std::cout << "  p50/p99/p99.9: " << out.p50_ns << " ns / " << out.p99_ns << " ns / " << out.p999_ns << " ns\n";
    std::cout << "  Fills / Vol  : " << out.stats.total_fills << " / " << out.stats.total_volume
              << " | Active Resting: " << out.stats.active_orders << "\n\n";
    return out;
}

int main() {
    constexpr size_t kNumOps = 1000000;
    std::mt19937_64 rng(42);
    std::uniform_int_distribution<int> kind_dist(0, 99);
    std::uniform_int_distribution<int> offset_dist(-12, 12);
    std::uniform_int_distribution<int64_t> qty_dist(1, 50);

    std::vector<BenchOp> ops;
    ops.reserve(kNumOps);
    std::vector<uint64_t> live_ids;
    live_ids.reserve(kNumOps);

    int64_t mid = 10000;
    const int64_t init_mid = mid;
    uint64_t next_id = 1;
    for (size_t i = 0; i < kNumOps; ++i) {
        if (i % 500 == 0) {
            mid += static_cast<int64_t>(rng() % 3) - 1;
        }
        int r = kind_dist(rng);
        if (r < 55 || live_ids.empty()) {
            Side s = (rng() & 1) ? Side::Sell : Side::Buy;
            int64_t px = (s == Side::Buy) ? (mid - 1 - static_cast<int64_t>(rng() % 10))
                                          : (mid + 1 + static_cast<int64_t>(rng() % 10));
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

    std::cout << "=== ApexLOB C++20 Head-to-Head Engine Benchmark (" << kNumOps
              << " mixed ops: 55% Limit / 30% Cancel / 15% IOC) ===\n\n";

    OrderBook map_book(262144);
    auto r_map = run_bench("OrderBook (std::map red-black tree + slab pool)", map_book, ops, init_mid);

    FlatOrderBook flat_book(1, 20000, 262144);
    auto r_flat = run_bench("FlatOrderBook (O(1) array + <bit> bitset + FlatIdIndex + slab pool)", flat_book, ops, init_mid);

    const double speedup = r_flat.pure_throughput_ops_sec / r_map.pure_throughput_ops_sec;
    std::cout << "=== Verification & Speedup ===\n";
    std::cout << "Identical Fills & Volume : "
              << ((r_map.stats.total_fills == r_flat.stats.total_fills &&
                   r_map.stats.total_volume == r_flat.stats.total_volume) ? "YES (100% EXACT MATCH)" : "MISMATCH!")
              << "\n";
    std::cout << "FlatOrderBook Speedup    : " << std::fixed << std::setprecision(2) << speedup << "x faster than std::map\n";
    return 0;
}
