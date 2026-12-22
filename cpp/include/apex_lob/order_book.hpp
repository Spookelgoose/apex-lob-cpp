#pragma once

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <deque>
#include <functional>
#include <limits>
#include <map>
#include <stdexcept>
#include <unordered_map>
#include <vector>

#include "types.hpp"

namespace apex_lob {

constexpr int32_t kNullIdx = -1;
constexpr size_t kMaxPoolCapacity = static_cast<size_t>(std::numeric_limits<int32_t>::max() / 2);

// Intrusive doubly-linked node stored inside a contiguous pre-allocated slab pool.
// Zero heap allocations (new/delete) occur on the hot matching / cancel path!
struct OrderNode {
    uint64_t order_id = 0;
    int64_t price_ticks = 0;
    int64_t qty = 0;
    Side side = Side::Buy;
    bool post_only = false;
    int32_t prev = kNullIdx;
    int32_t next = kNullIdx;
    bool active = false;
};

struct PriceLevel {
    int32_t head = kNullIdx;
    int32_t tail = kNullIdx;
    int64_t total_qty = 0;
    uint32_t order_count = 0;
};

class OrderBook {
public:
    explicit OrderBook(size_t initial_pool_capacity = 262144)
        : pool_(std::min(std::max<size_t>(initial_pool_capacity, 16), kMaxPoolCapacity)),
          free_list_() {
        const size_t cap = pool_.size();
        free_list_.reserve(cap);
        for (size_t i = cap; i > 0; --i) {
            free_list_.push_back(static_cast<int32_t>(i - 1));
        }
        order_index_.reserve(cap);
    }

    void reset() {
        bids_.clear();
        asks_.clear();
        order_index_.clear();
        recent_fills_.clear();
        free_list_.clear();
        for (size_t i = pool_.size(); i > 0; --i) {
            pool_[i - 1].active = false;
            free_list_.push_back(static_cast<int32_t>(i - 1));
        }
        seq_no_ = 0;
        stats_ = BookStats{};
    }

    // Submit a new order with strict price-time (FIFO) priority.
    OrderResult submit(uint64_t order_id, Side side, OrderType type, int64_t price_ticks, int64_t qty) {
        return submit_internal(order_id, side, type, price_ticks, qty, /*count_submission=*/true);
    }

    // O(1) cancel via hash map + intrusive doubly-linked list unlink.
    bool cancel(uint64_t order_id) {
        return cancel_internal(order_id, /*count_cancel=*/true);
    }

    // Exchange-accurate Modify:
    // - Same price & smaller qty -> in-place update preserving FIFO time priority (O(1)!)
    // - Price change or larger qty -> internal unlink + re-submit (loses priority, preserves PostOnly,
    //   and does NOT double-count submit/cancel metrics!)
    OrderResult modify(uint64_t order_id, int64_t new_price_ticks, int64_t new_qty) {
        OrderResult rej{OrderStatus::Rejected, order_id, 0, 0, 0, 0};
        if (new_price_ticks <= 0 || new_qty <= 0) {
            return rej;
        }
        auto it = order_index_.find(order_id);
        if (it == order_index_.end()) {
            return rej;
        }
        const int32_t idx = it->second;
        OrderNode& node = pool_[static_cast<size_t>(idx)];
        const Side side = node.side;
        const bool was_post_only = node.post_only;

        if (new_price_ticks == node.price_ticks && new_qty <= node.qty) {
            const int64_t delta = node.qty - new_qty;
            node.qty = new_qty;
            if (side == Side::Buy) {
                bids_[new_price_ticks].total_qty -= delta;
            } else {
                asks_[new_price_ticks].total_qty -= delta;
            }
            ++stats_.total_modifies;
            return OrderResult{OrderStatus::Accepted, order_id, 0, new_qty, 0, 0};
        }

        // Preserve PostOnly crossing rejection BEFORE removing the resting order!
        const OrderType reinsert_type = was_post_only ? OrderType::PostOnly : OrderType::Limit;
        if (was_post_only && would_cross(side, new_price_ticks)) {
            return rej;
        }

        cancel_internal(order_id, /*count_cancel=*/false);
        ++stats_.total_modifies;
        return submit_internal(order_id, side, reinsert_type, new_price_ticks, new_qty, /*count_submission=*/false);
    }

    std::vector<PriceLevelSnapshot> get_bids(size_t depth) const {
        std::vector<PriceLevelSnapshot> out;
        out.reserve(std::min(depth, bids_.size()));
        for (const auto& [px, lvl] : bids_) {
            if (out.size() >= depth) break;
            out.push_back(PriceLevelSnapshot{px, lvl.total_qty, lvl.order_count});
        }
        return out;
    }

    std::vector<PriceLevelSnapshot> get_asks(size_t depth) const {
        std::vector<PriceLevelSnapshot> out;
        out.reserve(std::min(depth, asks_.size()));
        for (const auto& [px, lvl] : asks_) {
            if (out.size() >= depth) break;
            out.push_back(PriceLevelSnapshot{px, lvl.total_qty, lvl.order_count});
        }
        return out;
    }

    BookStats stats() const { return stats_; }

    int64_t best_bid() const { return bids_.empty() ? 0 : bids_.begin()->first; }
    int64_t best_ask() const { return asks_.empty() ? 0 : asks_.begin()->first; }

    double order_book_imbalance() const {
        if (bids_.empty() || asks_.empty()) return 0.0;
        const double bq = static_cast<double>(bids_.begin()->second.total_qty);
        const double aq = static_cast<double>(asks_.begin()->second.total_qty);
        const double denom = bq + aq;
        return denom > 0.0 ? (bq - aq) / denom : 0.0;
    }

    const std::deque<FillEvent>& recent_fills() const { return recent_fills_; }
    void clear_recent_fills() { recent_fills_.clear(); }

    // FIFO drain of up to max_fills from the front without losing unread tail fills
    size_t pop_fills_into(size_t max_fills, FillEvent* out_buf) {
        if (!out_buf || max_fills == 0) return 0;
        const size_t n = std::min(max_fills, recent_fills_.size());
        for (size_t i = 0; i < n; ++i) {
            out_buf[i] = recent_fills_.front();
            recent_fills_.pop_front();
        }
        return n;
    }

    void set_record_fills(bool enabled) { record_fills_ = enabled; }

private:
    using BidMap = std::map<int64_t, PriceLevel, std::greater<int64_t>>;
    using AskMap = std::map<int64_t, PriceLevel, std::less<int64_t>>;
#ifdef __SIZEOF_INT128__
    using WideInt = __int128;
#else
    using WideInt = long double;
#endif

    OrderResult submit_internal(
        uint64_t order_id,
        Side side,
        OrderType type,
        int64_t price_ticks,
        int64_t qty,
        bool count_submission
    ) {
        OrderResult res{OrderStatus::Rejected, order_id, 0, qty, 0, 0};
        if (order_id == 0 || qty <= 0) {
            return res;
        }
        if (type != OrderType::Market && price_ticks <= 0) {
            return res;
        }
        if (order_index_.find(order_id) != order_index_.end()) {
            return res;
        }

        if (count_submission) {
            ++stats_.total_orders_submitted;
        }

        if (type == OrderType::PostOnly && would_cross(side, price_ticks)) {
            res.status = OrderStatus::Rejected;
            return res;
        }

        if (type == OrderType::FOK && !can_fill_completely(side, price_ticks, qty)) {
            res.status = OrderStatus::Cancelled;
            return res;
        }

        int64_t remaining = qty;
        WideInt total_notional_ticks = 0;
        uint32_t fills = 0;

        if (side == Side::Buy) {
            match_against_book(order_id, Side::Buy, type, price_ticks, remaining, total_notional_ticks, fills, asks_);
        } else {
            match_against_book(order_id, Side::Sell, type, price_ticks, remaining, total_notional_ticks, fills, bids_);
        }

        const int64_t filled = qty - remaining;
        res.filled_qty = filled;
        res.remaining_qty = remaining;
        res.fill_count = fills;
        if (filled > 0) {
            const WideInt scaled = (total_notional_ticks * static_cast<WideInt>(100)) / static_cast<WideInt>(filled);
            res.avg_fill_price_ticks_x100 = static_cast<int64_t>(scaled);
        }

        if (remaining == 0) {
            res.status = OrderStatus::Filled;
            return res;
        }

        if (type == OrderType::IOC || type == OrderType::Market || type == OrderType::FOK) {
            res.status = (filled > 0) ? OrderStatus::PartiallyFilled : OrderStatus::Cancelled;
            return res;
        }

        const int32_t node_idx = allocate_node();
        OrderNode& node = pool_[static_cast<size_t>(node_idx)];
        node.order_id = order_id;
        node.price_ticks = price_ticks;
        node.qty = remaining;
        node.side = side;
        node.post_only = (type == OrderType::PostOnly);
        node.prev = kNullIdx;
        node.next = kNullIdx;
        node.active = true;

        if (side == Side::Buy) {
            append_to_level(bids_[price_ticks], node_idx, remaining);
        } else {
            append_to_level(asks_[price_ticks], node_idx, remaining);
        }
        order_index_.emplace(order_id, node_idx);
        stats_.active_orders = order_index_.size();
        update_top_of_book_stats();

        res.status = (filled > 0) ? OrderStatus::PartiallyFilled : OrderStatus::Accepted;
        return res;
    }

    bool cancel_internal(uint64_t order_id, bool count_cancel) {
        auto it = order_index_.find(order_id);
        if (it == order_index_.end()) {
            return false;
        }
        const int32_t idx = it->second;
        const OrderNode& node = pool_[static_cast<size_t>(idx)];
        const Side side = node.side;
        const int64_t price = node.price_ticks;
        const int64_t qty = node.qty;

        if (side == Side::Buy) {
            auto lvl_it = bids_.find(price);
            if (lvl_it != bids_.end()) {
                unlink_from_level(lvl_it->second, idx, qty);
                if (lvl_it->second.order_count == 0) {
                    bids_.erase(lvl_it);
                }
            }
        } else {
            auto lvl_it = asks_.find(price);
            if (lvl_it != asks_.end()) {
                unlink_from_level(lvl_it->second, idx, qty);
                if (lvl_it->second.order_count == 0) {
                    asks_.erase(lvl_it);
                }
            }
        }

        order_index_.erase(it);
        release_node(idx);
        if (count_cancel) {
            ++stats_.total_cancels;
        }
        stats_.active_orders = order_index_.size();
        update_top_of_book_stats();
        return true;
    }

    bool would_cross(Side side, int64_t price_ticks) const {
        if (side == Side::Buy) {
            return !asks_.empty() && price_ticks >= asks_.begin()->first;
        }
        return !bids_.empty() && price_ticks <= bids_.begin()->first;
    }

    bool can_fill_completely(Side side, int64_t price_ticks, int64_t qty) const {
        int64_t avail = 0;
        if (side == Side::Buy) {
            for (const auto& [px, lvl] : asks_) {
                if (px > price_ticks) break;
                if (lvl.total_qty >= qty - avail) return true;  // Overflow-safe check
                avail += lvl.total_qty;
            }
        } else {
            for (const auto& [px, lvl] : bids_) {
                if (px < price_ticks) break;
                if (lvl.total_qty >= qty - avail) return true;  // Overflow-safe check
                avail += lvl.total_qty;
            }
        }
        return false;
    }

    template <typename BookMap>
    void match_against_book(
        uint64_t taker_id,
        Side aggressor_side,
        OrderType type,
        int64_t limit_price_ticks,
        int64_t& remaining,
        WideInt& total_notional_ticks,
        uint32_t& fill_count,
        BookMap& opposing_book
    ) {
        while (remaining > 0 && !opposing_book.empty()) {
            auto lvl_it = opposing_book.begin();
            const int64_t lvl_px = lvl_it->first;

            if (type != OrderType::Market) {
                if (aggressor_side == Side::Buy && lvl_px > limit_price_ticks) break;
                if (aggressor_side == Side::Sell && lvl_px < limit_price_ticks) break;
            }

            PriceLevel& lvl = lvl_it->second;
            while (remaining > 0 && lvl.head != kNullIdx) {
                const int32_t maker_idx = lvl.head;
                OrderNode& maker = pool_[static_cast<size_t>(maker_idx)];
                const int64_t exec_qty = std::min(remaining, maker.qty);

                remaining -= exec_qty;
                maker.qty -= exec_qty;
                lvl.total_qty -= exec_qty;
                total_notional_ticks += static_cast<WideInt>(exec_qty) * static_cast<WideInt>(lvl_px);
                ++fill_count;

                ++seq_no_;
                ++stats_.total_fills;
                stats_.total_volume += static_cast<uint64_t>(exec_qty);
                stats_.last_trade_ticks = lvl_px;

                if (record_fills_) {
                    if (recent_fills_.size() >= kMaxRecentFills) {
                        recent_fills_.pop_front();
                    }
                    recent_fills_.push_back(FillEvent{
                        seq_no_, maker.order_id, taker_id, lvl_px, exec_qty, aggressor_side
                    });
                }

                if (maker.qty == 0) {
                    const uint64_t dead_id = maker.order_id;
                    unlink_from_level(lvl, maker_idx, 0);
                    order_index_.erase(dead_id);
                    release_node(maker_idx);
                }
            }

            if (lvl.order_count == 0) {
                opposing_book.erase(lvl_it);
            }
        }
        stats_.active_orders = order_index_.size();
        update_top_of_book_stats();
    }

    int32_t allocate_node() {
        if (free_list_.empty()) {
            const size_t old_sz = pool_.size();
            if (old_sz >= kMaxPoolCapacity) {
                throw std::overflow_error("OrderBook slab pool reached maximum int32 capacity");
            }
            const size_t new_sz = std::min(kMaxPoolCapacity, old_sz == 0 ? size_t{1024} : old_sz * 2);
            pool_.resize(new_sz);
            free_list_.reserve(new_sz - old_sz);
            for (size_t i = new_sz; i > old_sz; --i) {
                free_list_.push_back(static_cast<int32_t>(i - 1));
            }
        }
        const int32_t idx = free_list_.back();
        free_list_.pop_back();
        return idx;
    }

    void release_node(int32_t idx) {
        OrderNode& node = pool_[static_cast<size_t>(idx)];
        node.active = false;
        node.post_only = false;
        node.prev = kNullIdx;
        node.next = kNullIdx;
        free_list_.push_back(idx);
    }

    void append_to_level(PriceLevel& lvl, int32_t idx, int64_t qty) {
        OrderNode& node = pool_[static_cast<size_t>(idx)];
        node.prev = lvl.tail;
        node.next = kNullIdx;
        if (lvl.tail != kNullIdx) {
            pool_[static_cast<size_t>(lvl.tail)].next = idx;
        } else {
            lvl.head = idx;
        }
        lvl.tail = idx;
        lvl.total_qty += qty;
        ++lvl.order_count;
    }

    void unlink_from_level(PriceLevel& lvl, int32_t idx, int64_t qty_to_subtract) {
        OrderNode& node = pool_[static_cast<size_t>(idx)];
        if (node.prev != kNullIdx) {
            pool_[static_cast<size_t>(node.prev)].next = node.next;
        } else {
            lvl.head = node.next;
        }
        if (node.next != kNullIdx) {
            pool_[static_cast<size_t>(node.next)].prev = node.prev;
        } else {
            lvl.tail = node.prev;
        }
        lvl.total_qty -= qty_to_subtract;
        if (lvl.order_count > 0) {
            --lvl.order_count;
        }
    }

    void update_top_of_book_stats() {
        stats_.best_bid_ticks = bids_.empty() ? 0 : bids_.begin()->first;
        stats_.best_ask_ticks = asks_.empty() ? 0 : asks_.begin()->first;
    }

    static constexpr size_t kMaxRecentFills = 16384;

    std::vector<OrderNode> pool_;
    std::vector<int32_t> free_list_;
    BidMap bids_;
    AskMap asks_;
    std::unordered_map<uint64_t, int32_t> order_index_;
    std::deque<FillEvent> recent_fills_;
    uint64_t seq_no_ = 0;
    BookStats stats_{};
    bool record_fills_ = true;
};

}  // namespace apex_lob
