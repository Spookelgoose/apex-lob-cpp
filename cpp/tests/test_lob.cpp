#include <cassert>
#include <iostream>
#include <vector>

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

int main() {
    test_fifo_price_time_priority();
    test_ioc_fok_post_only_semantics();
    test_cancel_and_modify_queue_priority();
    test_pool_growth_and_duplicate_id_guard();
    std::cout << "[PASS] All 4 C++20 Limit Order Book unit test suites passed!\n";
    return 0;
}
