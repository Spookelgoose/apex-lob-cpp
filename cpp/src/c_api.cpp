#include <algorithm>
#include <cstdint>
#include <limits>
#include <vector>

#include "apex_lob/order_book.hpp"

#ifdef _WIN32
#define APEX_EXPORT extern "C" __declspec(dllexport)
#else
#define APEX_EXPORT extern "C" __attribute__((visibility("default")))
#endif

struct COrderResult {
    uint8_t status;
    uint64_t order_id;
    int64_t filled_qty;
    int64_t remaining_qty;
    int64_t avg_fill_price_ticks_x100;
    uint32_t fill_count;
};

struct CPriceLevel {
    int64_t price_ticks;
    int64_t total_qty;
    uint32_t order_count;
};

struct CFillEvent {
    uint64_t seq_no;
    uint64_t maker_order_id;
    uint64_t taker_order_id;
    int64_t price_ticks;
    int64_t qty;
    uint8_t aggressor_side;
};

struct CBookStats {
    uint64_t total_orders_submitted;
    uint64_t total_cancels;
    uint64_t total_modifies;
    uint64_t total_fills;
    uint64_t total_volume;
    uint64_t active_orders;
    int64_t best_bid_ticks;
    int64_t best_ask_ticks;
    int64_t last_trade_ticks;
    double order_book_imbalance;
};

APEX_EXPORT void* lob_create(uint32_t pool_capacity) {
    try {
        if (pool_capacity > apex_lob::kMaxPoolCapacity) {
            return nullptr;
        }
        const size_t cap = pool_capacity > 0 ? static_cast<size_t>(pool_capacity) : size_t{65536};
        return new apex_lob::OrderBook(cap);
    } catch (...) {
        return nullptr;
    }
}

APEX_EXPORT void lob_destroy(void* handle) {
    try {
        delete static_cast<apex_lob::OrderBook*>(handle);
    } catch (...) {
    }
}

APEX_EXPORT void lob_reset(void* handle) {
    try {
        if (handle) static_cast<apex_lob::OrderBook*>(handle)->reset();
    } catch (...) {
    }
}

APEX_EXPORT void lob_set_record_fills(void* handle, uint8_t enabled) {
    try {
        if (handle) static_cast<apex_lob::OrderBook*>(handle)->set_record_fills(enabled != 0);
    } catch (...) {
    }
}

APEX_EXPORT COrderResult lob_submit(
    void* handle,
    uint64_t order_id,
    uint8_t side,
    uint8_t order_type,
    int64_t price_ticks,
    int64_t qty
) {
    COrderResult out{static_cast<uint8_t>(apex_lob::OrderStatus::Rejected), order_id, 0, qty, 0, 0};
    if (!handle || side > 1 || order_type > 4) {
        return out;
    }
    try {
        auto* book = static_cast<apex_lob::OrderBook*>(handle);
        auto r = book->submit(
            order_id,
            static_cast<apex_lob::Side>(side),
            static_cast<apex_lob::OrderType>(order_type),
            price_ticks,
            qty
        );
        out.status = static_cast<uint8_t>(r.status);
        out.order_id = r.order_id;
        out.filled_qty = r.filled_qty;
        out.remaining_qty = r.remaining_qty;
        out.avg_fill_price_ticks_x100 = r.avg_fill_price_ticks_x100;
        out.fill_count = r.fill_count;
    } catch (...) {
        out.status = static_cast<uint8_t>(apex_lob::OrderStatus::Rejected);
    }
    return out;
}

APEX_EXPORT uint8_t lob_cancel(void* handle, uint64_t order_id) {
    if (!handle) return 0;
    try {
        return static_cast<apex_lob::OrderBook*>(handle)->cancel(order_id) ? 1 : 0;
    } catch (...) {
        return 0;
    }
}

APEX_EXPORT COrderResult lob_modify(void* handle, uint64_t order_id, int64_t new_price_ticks, int64_t new_qty) {
    COrderResult out{static_cast<uint8_t>(apex_lob::OrderStatus::Rejected), order_id, 0, 0, 0, 0};
    if (!handle) return out;
    try {
        auto r = static_cast<apex_lob::OrderBook*>(handle)->modify(order_id, new_price_ticks, new_qty);
        out.status = static_cast<uint8_t>(r.status);
        out.order_id = r.order_id;
        out.filled_qty = r.filled_qty;
        out.remaining_qty = r.remaining_qty;
        out.avg_fill_price_ticks_x100 = r.avg_fill_price_ticks_x100;
        out.fill_count = r.fill_count;
    } catch (...) {
        out.status = static_cast<uint8_t>(apex_lob::OrderStatus::Rejected);
    }
    return out;
}

APEX_EXPORT CBookStats lob_get_stats(void* handle) {
    CBookStats out{};
    if (!handle) return out;
    try {
        auto* book = static_cast<apex_lob::OrderBook*>(handle);
        auto s = book->stats();
        out.total_orders_submitted = s.total_orders_submitted;
        out.total_cancels = s.total_cancels;
        out.total_modifies = s.total_modifies;
        out.total_fills = s.total_fills;
        out.total_volume = s.total_volume;
        out.active_orders = s.active_orders;
        out.best_bid_ticks = s.best_bid_ticks;
        out.best_ask_ticks = s.best_ask_ticks;
        out.last_trade_ticks = s.last_trade_ticks;
        out.order_book_imbalance = book->order_book_imbalance();
    } catch (...) {
    }
    return out;
}

APEX_EXPORT uint32_t lob_get_depth(void* handle, uint8_t side, uint32_t max_levels, CPriceLevel* out_buf) {
    if (!handle || !out_buf || max_levels == 0 || side > 1) return 0;
    try {
        auto* book = static_cast<apex_lob::OrderBook*>(handle);
        auto levels = (side == 0) ? book->get_bids(max_levels) : book->get_asks(max_levels);
        uint32_t n = static_cast<uint32_t>(levels.size());
        for (uint32_t i = 0; i < n; ++i) {
            out_buf[i].price_ticks = levels[i].price_ticks;
            out_buf[i].total_qty = levels[i].total_qty;
            out_buf[i].order_count = levels[i].order_count;
        }
        return n;
    } catch (...) {
        return 0;
    }
}

APEX_EXPORT uint32_t lob_pop_fills(void* handle, uint32_t max_fills, CFillEvent* out_buf) {
    if (!handle || !out_buf || max_fills == 0) return 0;
    try {
        auto* book = static_cast<apex_lob::OrderBook*>(handle);
        const size_t cap = std::min<size_t>(max_fills, book->recent_fills().size());
        if (cap == 0) return 0;
        std::vector<apex_lob::FillEvent> tmp(cap);
        const size_t count = book->pop_fills_into(cap, tmp.data());
        for (size_t i = 0; i < count; ++i) {
            out_buf[i].seq_no = tmp[i].seq_no;
            out_buf[i].maker_order_id = tmp[i].maker_order_id;
            out_buf[i].taker_order_id = tmp[i].taker_order_id;
            out_buf[i].price_ticks = tmp[i].price_ticks;
            out_buf[i].qty = tmp[i].qty;
            out_buf[i].aggressor_side = static_cast<uint8_t>(tmp[i].aggressor_side);
        }
        return static_cast<uint32_t>(count);
    } catch (...) {
        return 0;
    }
}
