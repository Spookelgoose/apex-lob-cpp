#include <cassert>
#include <iostream>
#include <random>
#include <vector>

#include "apex_lob/flat_order_book.hpp"
#include "apex_lob/latency_sim.hpp"
#include "apex_lob/order_book.hpp"

using namespace apex_lob;

static void test_fifo_price_time_priority() {
    OrderBook book(1024);
    assert(book.submit(1, Side::Sell, OrderType::Limit, 10050, 10).status == OrderStatus::Accepted);
    assert(book.submit(2, Side::Sell, OrderType::Limit, 10050, 15).status == OrderStatus::Accepted);
    assert(book.submit(3, Side::Sell, OrderType::Limit, 10040, 5).status == OrderStatus::Accepted);

    assert(book.best_ask() == 10040);

    // Aggressive buy sweeps 5 @ 10040 (id 3), 10 @ 10050 (id 1), 5 @ 10050 (id 2) -> total 20
    auto res = book.submit(10, Side::Buy, OrderType::Limit, 10050, 20);
    assert(res.status == OrderStatus::Filled);
    assert(res.filled_qty == 20);
    assert(res.remaining_qty == 0);
    assert(res.fill_count == 3);

    const auto& fills = book.recent_fills();
    assert(fills.size() == 3);
    assert(fills[0].maker_order_id == 3 && fills[0].price_ticks == 10040 && fills[0].qty == 5);
    assert(fills[1].maker_order_id == 1 && fills[1].price_ticks == 10050 && fills[1].qty == 10);
    assert(fills[2].maker_order_id == 2 && fills[2].price_ticks == 10050 && fills[2].qty == 5);

    auto asks = book.get_asks(5);
    assert(asks.size() == 1 && asks[0].price_ticks == 10050 && asks[0].total_qty == 10 && asks[0].order_count == 1);
}

static void test_ioc_fok_post_only_semantics() {
    OrderBook book(1024);
    book.submit(1, Side::Sell, OrderType::Limit, 10000, 10);
    book.submit(2, Side::Sell, OrderType::Limit, 10010, 10);

    // PostOnly crossing spread MUST be rejected with zero mutation
    auto po = book.submit(3, Side::Buy, OrderType::PostOnly, 10000, 5);
    assert(po.status == OrderStatus::Rejected);
    assert(book.stats().total_fills == 0);
    assert(book.best_ask() == 10000);

    // PostOnly passive MUST rest on book
    auto po_ok = book.submit(4, Side::Buy, OrderType::PostOnly, 9990, 5);
    assert(po_ok.status == OrderStatus::Accepted);
    assert(book.best_bid() == 9990);

    // FOK asking for 25 at 10010 when only 20 available -> atomic CANCEL with zero mutation!
    auto fok_fail = book.submit(5, Side::Buy, OrderType::FOK, 10010, 25);
    assert(fok_fail.status == OrderStatus::Cancelled);
    assert(fok_fail.filled_qty == 0);
    assert(book.stats().total_fills == 0);

    // FOK asking for 20 at 10010 -> atomic FILL of all 20
    auto fok_ok = book.submit(6, Side::Buy, OrderType::FOK, 10010, 20);
    assert(fok_ok.status == OrderStatus::Filled);
    assert(fok_ok.filled_qty == 20);
    assert(book.best_ask() == 0);

    // IOC partially fills available liquidity and cancels remainder without resting
    book.submit(7, Side::Sell, OrderType::Limit, 10020, 8);
    auto ioc = book.submit(8, Side::Buy, OrderType::IOC, 10020, 15);
    assert(ioc.status == OrderStatus::PartiallyFilled);
    assert(ioc.filled_qty == 8);
    assert(ioc.remaining_qty == 7);
    assert(book.best_bid() == 9990);  // Remainder did NOT rest at 10020!
}

static void test_cancel_and_modify_queue_priority() {
    OrderBook book(1024);
    book.submit(101, Side::Buy, OrderType::Limit, 10000, 10);
    book.submit(102, Side::Buy, OrderType::Limit, 10000, 10);
    book.submit(103, Side::Buy, OrderType::Limit, 10000, 10);

    // Cancel middle order in O(1)
    assert(book.cancel(102));
    assert(!book.cancel(102));  // Idempotent false on double cancel

    // Reduce qty of 101 in-place -> MUST preserve queue priority ahead of 103!
    auto m1 = book.modify(101, 10000, 6);
    assert(m1.status == OrderStatus::Accepted);

    book.clear_recent_fills();
    book.submit(200, Side::Sell, OrderType::Market, 0, 8);
    const auto& fills = book.recent_fills();
    assert(fills.size() == 2);
    assert(fills[0].maker_order_id == 101 && fills[0].qty == 6);
    assert(fills[1].maker_order_id == 103 && fills[1].qty == 2);

    // Increase qty of 103 -> MUST lose priority behind newly placed 104!
    book.submit(104, Side::Buy, OrderType::Limit, 10000, 5);
    auto m2 = book.modify(103, 10000, 12);
    assert(m2.status == OrderStatus::Accepted);

    book.clear_recent_fills();
    book.submit(201, Side::Sell, OrderType::Market, 0, 6);
    const auto& fills2 = book.recent_fills();
    assert(fills2.size() == 2);
    assert(fills2[0].maker_order_id == 104 && fills2[0].qty == 5);
    assert(fills2[1].maker_order_id == 103 && fills2[1].qty == 1);
}

static void test_pool_growth_and_duplicate_id_guard() {
    OrderBook book(8);  // Deliberately tiny pool to verify safe dynamic slab expansion
    for (uint64_t i = 1; i <= 100; ++i) {
        auto r = book.submit(i, Side::Buy, OrderType::Limit, 9000 + static_cast<int64_t>(i % 20), 10);
        assert(r.status == OrderStatus::Accepted);
    }
    // Duplicate ID rejected
    assert(book.submit(50, Side::Buy, OrderType::Limit, 9000, 10).status == OrderStatus::Rejected);
    assert(book.stats().active_orders == 100);
}

static void test_differential_fuzz_map_vs_flat_book() {
    // 10,000 randomized exchange operations verifying bit-for-bit equivalence between
    // std::map OrderBook and O(1) direct-indexed FlatOrderBook!
    OrderBook ref_book(16384);
    FlatOrderBook flat_book(1, 20000, 16384);

    std::mt19937_64 rng(20261223ULL);
    std::vector<uint64_t> live_ids;
    live_ids.reserve(10000);
    int64_t mid = 10000;
    uint64_t next_id = 1;

    for (int step = 0; step < 10000; ++step) {
        if (step % 200 == 0) mid += static_cast<int64_t>(rng() % 5) - 2;
        int op = static_cast<int>(rng() % 100);

        if (op < 50 || live_ids.empty()) {
            Side s = (rng() & 1) ? Side::Sell : Side::Buy;
            int64_t px = mid + static_cast<int64_t>(rng() % 17) - 8;
            int64_t qty = static_cast<int64_t>((rng() % 40) + 1);
            OrderType ot = (op < 35) ? OrderType::Limit
                         : (op < 40) ? OrderType::PostOnly
                         : (op < 45) ? OrderType::IOC
                         : (op < 48) ? OrderType::FOK
                                     : OrderType::Market;
            uint64_t oid = next_id++;
            auto r1 = ref_book.submit(oid, s, ot, ot == OrderType::Market ? 0 : px, qty);
            auto r2 = flat_book.submit(oid, s, ot, ot == OrderType::Market ? 0 : px, qty);
            assert(r1.status == r2.status);
            assert(r1.filled_qty == r2.filled_qty);
            assert(r1.remaining_qty == r2.remaining_qty);
            assert(r1.avg_fill_price_ticks_x100 == r2.avg_fill_price_ticks_x100);
            assert(r1.fill_count == r2.fill_count);
            if ((ot == OrderType::Limit || ot == OrderType::PostOnly) &&
                (r1.status == OrderStatus::Accepted || r1.status == OrderStatus::PartiallyFilled)) {
                live_ids.push_back(oid);
            }
        } else if (op < 75) {
            size_t pick = rng() % live_ids.size();
            uint64_t oid = live_ids[pick];
            live_ids[pick] = live_ids.back();
            live_ids.pop_back();
            assert(ref_book.cancel(oid) == flat_book.cancel(oid));
        } else {
            size_t pick = rng() % live_ids.size();
            uint64_t oid = live_ids[pick];
            int64_t new_px = mid + static_cast<int64_t>(rng() % 13) - 6;
            int64_t new_qty = static_cast<int64_t>((rng() % 30) + 1);
            auto r1 = ref_book.modify(oid, new_px, new_qty);
            auto r2 = flat_book.modify(oid, new_px, new_qty);
            assert(r1.status == r2.status);
            assert(r1.filled_qty == r2.filled_qty);
            assert(r1.remaining_qty == r2.remaining_qty);
            assert(r1.avg_fill_price_ticks_x100 == r2.avg_fill_price_ticks_x100);
        }

        auto s1 = ref_book.stats();
        auto s2 = flat_book.stats();
        assert(s1.best_bid_ticks == s2.best_bid_ticks);
        assert(s1.best_ask_ticks == s2.best_ask_ticks);
        assert(s1.active_orders == s2.active_orders);
        assert(s1.total_fills == s2.total_fills);
        assert(s1.total_volume == s2.total_volume);
        assert(s1.last_trade_ticks == s2.last_trade_ticks);
        assert(s1.total_cancels == s2.total_cancels);
        assert(s1.total_modifies == s2.total_modifies);
    }
}

static void test_latency_queue_and_cancel_race_mechanics() {
    // 1. FIFO Queue Conservation:
    //    Resting bid at 10000 sits behind 100 lots of queue depth.
    //    An 80-lot sell at 10000 MUST NOT fill us (0 fills); a subsequent 50-lot sell fills exactly 30 lots!
    {
        std::vector<TapeEvent> tape = {
            {1000, TapeKind::Quote, Side::Buy,  10000, 100},
            {1000, TapeKind::Quote, Side::Sell, 10002, 100},
            {2000, TapeKind::Trade, Side::Sell, 10000, 80},   // drains queue_ahead 100 -> 20 (0 fill!)
            {3000, TapeKind::Trade, Side::Sell, 10000, 50},   // drains remaining 20 + fills 30 of our quote!
        };
        LatencySimConfig cfg{};
        cfg.md_latency_us = 0;
        cfg.oe_latency_us = 0;
        cfg.quote_qty_lots = 100;
        cfg.half_spread_ticks = 1.0;
        auto res = LatencyReplayEngine(cfg).run(tape);
        assert(res.total_fills == 1);
        assert(res.filled_lots == 30);
        assert(res.final_inventory_lots == 30);
    }

    // 2. Cancel-vs-Fill Latency Race:
    //    Market sits at 10000 / 10002 (mid=10001). With half_spread=1.0 -> Bid=10000, Ask=10002.
    //    At t=5000us, Ask drops to 10001 and Bid drops to 9999 (mid=10000 -> target Bid=9999, wait with half_spread=2.0:
    //    initially Bid=9999; let's keep half_spread=1.5 -> at mid=10001: floor(9999.5)=9999; at mid=10000.5: floor(9999)=9999).
    //    Cleanest exact race:
    //    t=1000us: Bid=10000, Ask=10004 (mid=10002, half_spread=2.0 -> Bid=10000, Ask=10004)
    //    t=5000us: Ask drops to 10001 (mid=10000.5 -> floor(10000.5 - 2.0) = 9998! Fast MM pulls 10000 -> re-quotes 9998!)
    //    t=7000us: Aggressive seller sweeps through 10000 at 9999!
    //    - Fast (0us): already moved bid down to 9998 -> 0 fills, 1 successful cancel!
    //    - Slow (2500us one-way / 5000us RTT): still resting stale bid at 10000 -> picked off at 10000!
    {
        std::vector<TapeEvent> tape = {
            {1000, TapeKind::Quote, Side::Buy,  10000, 50},
            {1000, TapeKind::Quote, Side::Sell, 10004, 50},
            {5000, TapeKind::Quote, Side::Sell, 10001, 50},
            {7000, TapeKind::Trade, Side::Sell, 9999,  200},
            {9000, TapeKind::Quote, Side::Buy,  9998,  50},
            {9000, TapeKind::Quote, Side::Sell, 9999,  50},
        };

        LatencySimConfig fast{};
        fast.md_latency_us = 0;
        fast.oe_latency_us = 0;
        fast.quote_qty_lots = 100;
        fast.half_spread_ticks = 2.0;
        auto r_fast = LatencyReplayEngine(fast).run(tape);
        assert(r_fast.total_fills == 0);
        assert(r_fast.cancels_succeeded >= 1);

        LatencySimConfig slow = fast;
        slow.md_latency_us = 2500;
        slow.oe_latency_us = 2500;
        auto r_slow = LatencyReplayEngine(slow).run(tape);
        assert(r_slow.total_fills == 1);
        assert(r_slow.cancel_race_pickoffs == 1);
        assert(r_slow.mtm_pnl_usd < 0.0);  // picked off at 10000 while market fell to 9998.5!
    }

    // 3. No Phantom Quote-Cancel Fills + Zero Stale Queue Ahead:
    //    t=1000: Bid=10000/50, Ask=10002/50 -> at RTT=10000us, bid rests at t=11000 behind 50 lots.
    //    t=15000 (AFTER bid is resting!): another maker cancels 10000 so exch_bid drops to 9999 while Ask stays 10002.
    //      -> ZERO phantom fills! AND stale queue_ahead_lots MUST reset to 0!
    //    t=16000: a 20-lot sell trade hits 10000 -> MUST fill all 20 lots immediately (not blocked by stale 50 lots)!
    {
        std::vector<TapeEvent> tape = {
            {1000,  TapeKind::Quote, Side::Buy,  10000, 50},
            {1000,  TapeKind::Quote, Side::Sell, 10002, 50},
            {15000, TapeKind::Quote, Side::Buy,  9999,  50},
            {15000, TapeKind::Quote, Side::Sell, 10002, 50},
            {16000, TapeKind::Trade, Side::Sell, 10000, 20},
        };
        LatencySimConfig cfg{};
        cfg.md_latency_us = 5000;
        cfg.oe_latency_us = 5000;
        cfg.quote_qty_lots = 100;
        cfg.half_spread_ticks = 1.0;
        auto r = LatencyReplayEngine(cfg).run(tape);
        assert(r.total_fills == 1);
        assert(r.filled_lots == 20);  // 0 phantom fill at t=15000; exact 20-lot fill at t=16000 with queue_ahead=0!
    }

    // 4. Behind-BBO Queue Inheritance (No Queue-Jumping):
    //    t=1000: Bid=10000/50, Ask=10004/50 (mid=10002); with half_spread=3.0 -> Bid rests BEHIND BBO at 9999.
    //    t=2000: Market retreats to Bid=9999/80, Ask=10001/50 -> our 9999 bid inherits 80 lots ahead (no queue jumping!).
    //    t=3000: 60-lot sell at 9999 -> drains 80 -> 20 ahead -> MUST NOT fill us!
    {
        std::vector<TapeEvent> tape = {
            {1000, TapeKind::Quote, Side::Buy,  10000, 50},
            {1000, TapeKind::Quote, Side::Sell, 10004, 50},
            {2000, TapeKind::Quote, Side::Buy,  9999,  80},
            {2000, TapeKind::Quote, Side::Sell, 10001, 50},
            {3000, TapeKind::Trade, Side::Sell, 9999,  60},
        };
        LatencySimConfig cfg{};
        cfg.md_latency_us = 0;
        cfg.oe_latency_us = 0;
        cfg.quote_qty_lots = 100;
        cfg.half_spread_ticks = 3.0;
        auto r = LatencyReplayEngine(cfg).run(tape);
        assert(r.total_fills == 0);
    }

    // 5. Audit Regression C1: Behind-BBO quote MUST NOT get a 0-queue-ahead fill on an exact-price trade
    //    before ExchBBO retreats to that level; strict price-through DOES fill it.
    {
        std::vector<TapeEvent> tape_exact = {
            {1000, TapeKind::Quote, Side::Buy,  10000, 50},
            {1000, TapeKind::Quote, Side::Sell, 10004, 50},
            {2000, TapeKind::Trade, Side::Sell, 9999,  50},  // exact price of behind-BBO bid -> NO queue-jump fill!
        };
        LatencySimConfig cfg{};
        cfg.md_latency_us = 0;
        cfg.oe_latency_us = 0;
        cfg.quote_qty_lots = 100;
        cfg.half_spread_ticks = 3.0;
        auto r_exact = LatencyReplayEngine(cfg).run(tape_exact);
        assert(r_exact.total_fills == 0);

        std::vector<TapeEvent> tape_through = {
            {1000, TapeKind::Quote, Side::Buy,  10000, 50},
            {1000, TapeKind::Quote, Side::Sell, 10004, 50},
            {2000, TapeKind::Trade, Side::Sell, 9998,  10},  // strict price-through (< 9999) -> fills!
        };
        auto r_through = LatencyReplayEngine(cfg).run(tape_through);
        assert(r_through.total_fills == 1);
        assert(r_through.filled_lots == 100);
        assert(r_through.cancel_race_pickoffs == 1);
    }

    // 6. Audit Regression C2: At 0us latency, ExchBBO pushes StratBBO BEFORE StratFillAck on price-through sweeps,
    //    so the re-quoted PostOnly order sees the updated BBO -> ZERO spurious PostOnly rejects!
    {
        std::vector<TapeEvent> tape = {
            {1000, TapeKind::Quote, Side::Buy,  10000, 50},
            {1000, TapeKind::Quote, Side::Sell, 10002, 50},
            {2000, TapeKind::Quote, Side::Buy,  9995,  50},
            {2000, TapeKind::Quote, Side::Sell, 9997,  50},  // sweeps resting bid @ 10000 (ask 9997 <= 10000)
            {3000, TapeKind::Quote, Side::Buy,  10010, 50},
            {3000, TapeKind::Quote, Side::Sell, 10012, 50},  // sweeps resting ask @ 9998/9997
        };
        LatencySimConfig cfg{};
        cfg.md_latency_us = 0;
        cfg.oe_latency_us = 0;
        cfg.quote_qty_lots = 100;
        cfg.half_spread_ticks = 1.0;
        auto r = LatencyReplayEngine(cfg).run(tape);
        assert(r.total_fills >= 2);
        assert(r.post_only_rejects == 0);
        assert(r.cancels_too_late == 0);
    }
}

static void test_flat_book_and_id_index_guards() {
    // Audit Regression H4: FlatIdIndex guards sentinel key == 0 on find/insert/erase
    FlatIdIndex idx(16);
    assert(idx.find(0) == kNullIdx);
    assert(!idx.erase(0));
    bool threw_zero = false;
    try {
        idx.insert(0, 42);
    } catch (const std::invalid_argument&) {
        threw_zero = true;
    }
    assert(threw_zero);
    idx.insert(123, 7);
    assert(idx.find(123) == 7);
    assert(idx.find(0) == kNullIdx);
    assert(idx.erase(123));
    assert(idx.find(123) == kNullIdx);

    // Audit Regression H5: FlatOrderBook constructor validates min_price_ticks >= 1 && max >= min,
    // and in_range() handles extreme int64_t ticks without signed overflow UB.
    for (auto [lo, hi] : std::vector<std::pair<int64_t, int64_t>>{{0, 100}, {-10, 100}, {500, 100}}) {
        bool threw = false;
        try {
            FlatOrderBook bad(lo, hi, 16);
            (void)bad;
        } catch (const std::invalid_argument&) {
            threw = true;
        }
        assert(threw);
    }

    FlatOrderBook fb(100, 200, 32);
    assert(fb.submit(1, Side::Buy, OrderType::Limit, std::numeric_limits<int64_t>::max(), 10).status == OrderStatus::Rejected);
    assert(fb.submit(2, Side::Buy, OrderType::Limit, std::numeric_limits<int64_t>::min(), 10).status == OrderStatus::Rejected);
    assert(fb.submit(3, Side::Buy, OrderType::Limit, 150, 10).status == OrderStatus::Accepted);
    assert(fb.modify(3, std::numeric_limits<int64_t>::max(), 10).status == OrderStatus::Rejected);
    assert(fb.best_bid() == 150);
}

int main() {
    test_fifo_price_time_priority();
    test_ioc_fok_post_only_semantics();
    test_cancel_and_modify_queue_priority();
    test_pool_growth_and_duplicate_id_guard();
    test_differential_fuzz_map_vs_flat_book();
    test_latency_queue_and_cancel_race_mechanics();
    test_flat_book_and_id_index_guards();
    std::cout << "[PASS] All 7 C++20 Limit Order Book & Latency-Race suites passed (incl. 10k fuzz + queue/race + H4/H5 guards)!\n";
    return 0;
}
