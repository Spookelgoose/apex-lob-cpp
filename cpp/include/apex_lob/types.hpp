#pragma once

#include <cstdint>

namespace apex_lob {

enum class Side : uint8_t {
    Buy = 0,
    Sell = 1,
};

enum class OrderType : uint8_t {
    Limit = 0,     // Good-Til-Cancelled limit order
    Market = 1,    // Sweeps opposing book immediately
    IOC = 2,       // Immediate-Or-Cancel (partial fill allowed, rest cancelled)
    FOK = 3,       // Fill-Or-Kill (atomic all-or-nothing, zero partial mutation)
    PostOnly = 4,  // Maker-only limit (rejected if it would immediately cross spread)
};

enum class OrderStatus : uint8_t {
    Accepted = 0,
    PartiallyFilled = 1,
    Filled = 2,
    Cancelled = 3,
    Rejected = 4,
};

struct FillEvent {
    uint64_t seq_no;
    uint64_t maker_order_id;
    uint64_t taker_order_id;
    int64_t price_ticks;
    int64_t qty;
    Side aggressor_side;
};

struct OrderResult {
    OrderStatus status;
    uint64_t order_id;
    int64_t filled_qty;
    int64_t remaining_qty;
    int64_t avg_fill_price_ticks_x100;  // Fixed-point average fill price * 100
    uint32_t fill_count;
};

struct PriceLevelSnapshot {
    int64_t price_ticks;
    int64_t total_qty;
    uint32_t order_count;
};

struct BookStats {
    uint64_t total_orders_submitted;
    uint64_t total_cancels;
    uint64_t total_modifies;
    uint64_t total_fills;
    uint64_t total_volume;
    uint64_t active_orders;
    int64_t best_bid_ticks;  // 0 if empty
    int64_t best_ask_ticks;  // 0 if empty
    int64_t last_trade_ticks;
};

}  // namespace apex_lob
