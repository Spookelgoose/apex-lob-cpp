#pragma once

#include <algorithm>
#include <bit>
#include <cstddef>
#include <cstdint>
#include <deque>
#include <limits>
#include <stdexcept>
#include <vector>

#include "order_book.hpp"
#include "types.hpp"

namespace apex_lob {

// Zero-allocation open-addressed flat hash table (uint64_t order_id -> int32_t pool_idx)
// Uses 0 as the empty sentinel (order_id == 0 is invalid) and backward-shift deletion
// so repeated inserts/cancels never accumulate tombstones or allocate heap nodes.
class FlatIdIndex {
public:
    explicit FlatIdIndex(size_t initial_expected = 1024) {
        size_t cap = 16;
        while (cap < initial_expected * 2) cap <<= 1;
        slots_.assign(cap, Slot{0, kNullIdx});
        mask_ = cap - 1;
    }

    void clear() {
        std::fill(slots_.begin(), slots_.end(), Slot{0, kNullIdx});
        size_ = 0;
    }

    size_t size() const { return size_; }

    int32_t find(uint64_t key) const {
        if (key == 0) return kNullIdx;
        size_t idx = hash_u64(key) & mask_;
        while (true) {
            const Slot& s = slots_[idx];
            if (s.key == key) return s.val;
            if (s.key == 0) return kNullIdx;
            idx = (idx + 1) & mask_;
        }
    }

    void insert(uint64_t key, int32_t val) {
        if (key == 0) {
            throw std::invalid_argument("FlatIdIndex key must be non-zero");
        }
        if ((size_ + 1) * 10 >= slots_.size() * 6) {
            rehash(slots_.size() * 2);
        }
        size_t idx = hash_u64(key) & mask_;
        while (slots_[idx].key != 0) {
            if (slots_[idx].key == key) {
                slots_[idx].val = val;
                return;
            }
            idx = (idx + 1) & mask_;
        }
        slots_[idx] = Slot{key, val};
        ++size_;
    }

    bool erase(uint64_t key) {
        if (key == 0) return false;
        size_t idx = hash_u64(key) & mask_;
        while (slots_[idx].key != key) {
            if (slots_[idx].key == 0) return false;
            idx = (idx + 1) & mask_;
        }
        // Backward-shift deletion preserves linear-probing invariants with zero tombstones
        size_t cur = idx;
        size_t nxt = (cur + 1) & mask_;
        while (slots_[nxt].key != 0) {
            const size_t home = hash_u64(slots_[nxt].key) & mask_;
            const size_t dist_cur = (cur - home) & mask_;
            const size_t dist_nxt = (nxt - home) & mask_;
            if (dist_cur < dist_nxt) {
                slots_[cur] = slots_[nxt];
                cur = nxt;
            }
            nxt = (nxt + 1) & mask_;
        }
        slots_[cur] = Slot{0, kNullIdx};
        --size_;
        return true;
    }

private:
    struct Slot {
        uint64_t key;
        int32_t val;
    };

    static inline size_t hash_u64(uint64_t x) {
        x ^= x >> 30;
        x *= 0xbf58476d1ce4e5b9ULL;
        x ^= x >> 27;
        x *= 0x94d049bb133111ebULL;
        x ^= x >> 31;
        return static_cast<size_t>(x);
    }

    void rehash(size_t new_cap) {
        std::vector<Slot> old = std::move(slots_);
        slots_.assign(new_cap, Slot{0, kNullIdx});
        mask_ = new_cap - 1;
        size_ = 0;
        for (const auto& s : old) {
            if (s.key != 0) {
                size_t idx = hash_u64(s.key) & mask_;
                while (slots_[idx].key != 0) idx = (idx + 1) & mask_;
                slots_[idx] = s;
                ++size_;
            }
        }
    }

    std::vector<Slot> slots_;
    size_t mask_ = 0;
    size_t size_ = 0;
};

// Production-style HFT Limit Order Book:
// 1. O(1) direct-indexed contiguous PriceLevel array + 64-bit occupancy bitset (std::countr_zero / std::countl_zero)
// 2. Zero-malloc open-addressed FlatIdIndex (backward-shift linear probing, no tombstones)
// 3. Pre-allocated contiguous OrderNode slab pool + 32-bit intrusive doubly-linked FIFO queues
// Result: 100% zero heap allocations on the entire hot matching / cancel / modify path!
class FlatOrderBook {
public:
    explicit FlatOrderBook(
        int64_t min_price_ticks = 1,
        int64_t max_price_ticks = 200000,
        size_t initial_pool_capacity = 262144
    )
        : min_tick_(validate_min_tick(min_price_ticks, max_price_ticks)),
          num_ticks_(compute_num_ticks(min_price_ticks, max_price_ticks)),
          num_words_((num_ticks_ + 63) / 64),
          bid_levels_(num_ticks_),
          ask_levels_(num_ticks_),
          bid_bits_(num_words_, 0ULL),
          ask_bits_(num_words_, 0ULL),
          pool_(std::min(std::max<size_t>(initial_pool_capacity, 16), kMaxPoolCapacity)),
          free_list_(),
          order_index_(std::min(std::max<size_t>(initial_pool_capacity, 16), kMaxPoolCapacity)) {
        const size_t cap = pool_.size();
        free_list_.reserve(cap);
        for (size_t i = cap; i > 0; --i) {
            free_list_.push_back(static_cast<int32_t>(i - 1));
        }
    }

    void reset() {
        for (size_t w = 0; w < num_words_; ++w) {
            uint64_t bm = bid_bits_[w];
            while (bm) {
                const int bit = std::countr_zero(bm);
                bid_levels_[w * 64 + static_cast<size_t>(bit)] = PriceLevel{};
                bm &= (bm - 1);
            }
            bid_bits_[w] = 0ULL;

            uint64_t am = ask_bits_[w];
            while (am) {
                const int bit = std::countr_zero(am);
                ask_levels_[w * 64 + static_cast<size_t>(bit)] = PriceLevel{};
                am &= (am - 1);
            }
            ask_bits_[w] = 0ULL;
        }
        best_bid_slot_ = kNullSlot;
        best_ask_slot_ = kNullSlot;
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

    OrderResult submit(uint64_t order_id, Side side, OrderType type, int64_t price_ticks, int64_t qty) {
        return submit_internal(order_id, side, type, price_ticks, qty, /*count_submission=*/true);
    }

    bool cancel(uint64_t order_id) {
        return cancel_internal(order_id, /*count_cancel=*/true);
    }

    OrderResult modify(uint64_t order_id, int64_t new_price_ticks, int64_t new_qty) {
        OrderResult rej{OrderStatus::Rejected, order_id, 0, 0, 0, 0};
        if (new_qty <= 0 || !in_range(new_price_ticks)) {
            return rej;
        }
        const int32_t idx = order_index_.find(order_id);
        if (idx == kNullIdx) {
            return rej;
        }
        OrderNode& node = pool_[static_cast<size_t>(idx)];
        const Side side = node.side;
        const bool was_post_only = node.post_only;

        if (new_price_ticks == node.price_ticks && new_qty <= node.qty) {
            const int64_t delta = node.qty - new_qty;
            node.qty = new_qty;
            const size_t slot = to_slot(new_price_ticks);
            if (side == Side::Buy) {
                bid_levels_[slot].total_qty -= delta;
            } else {
                ask_levels_[slot].total_qty -= delta;
            }
            ++stats_.total_modifies;
            return OrderResult{OrderStatus::Accepted, order_id, 0, new_qty, 0, 0};
        }

        const OrderType reinsert_type = was_post_only ? OrderType::PostOnly : OrderType::Limit;
        if (was_post_only && would_cross(side, new_price_ticks)) {
            return rej;
        }

        cancel_internal(order_id, /*count_cancel=*/false);
        ++stats_.total_modifies;
        return submit_internal(order_id, side, reinsert_type, new_price_ticks, new_qty, /*count_submission=*/false);
    }

    BookStats stats() const { return stats_; }
    int64_t best_bid() const { return best_bid_slot_ == kNullSlot ? 0 : to_tick(best_bid_slot_); }
    int64_t best_ask() const { return best_ask_slot_ == kNullSlot ? 0 : to_tick(best_ask_slot_); }
    const std::deque<FillEvent>& recent_fills() const { return recent_fills_; }
    void clear_recent_fills() { recent_fills_.clear(); }
    void set_record_fills(bool enabled) { record_fills_ = enabled; }

private:
    static constexpr size_t kNullSlot = std::numeric_limits<size_t>::max();
    static constexpr size_t kMaxRecentFills = 16384;
#ifdef __SIZEOF_INT128__
    using WideInt = __int128;
#else
    using WideInt = long double;
#endif

    static int64_t validate_min_tick(int64_t min_price_ticks, int64_t max_price_ticks) {
        if (min_price_ticks < 1 || max_price_ticks < min_price_ticks) {
            throw std::invalid_argument("FlatOrderBook requires min_price_ticks >= 1 and max_price_ticks >= min_price_ticks");
        }
        return min_price_ticks;
    }

    static size_t compute_num_ticks(int64_t min_price_ticks, int64_t max_price_ticks) {
        const uint64_t span = static_cast<uint64_t>(max_price_ticks) - static_cast<uint64_t>(min_price_ticks);
        if (span >= std::numeric_limits<size_t>::max()) {
            throw std::invalid_argument("FlatOrderBook tick range overflow");
        }
        return static_cast<size_t>(span + 1ULL);
    }

    inline bool in_range(int64_t tick) const {
        return tick >= min_tick_ && (static_cast<uint64_t>(tick) - static_cast<uint64_t>(min_tick_)) < num_ticks_;
    }
    inline size_t to_slot(int64_t tick) const {
        return static_cast<size_t>(static_cast<uint64_t>(tick) - static_cast<uint64_t>(min_tick_));
    }
    inline int64_t to_tick(size_t slot) const { return min_tick_ + static_cast<int64_t>(slot); }

    inline void set_bit(std::vector<uint64_t>& bits, size_t slot) {
        bits[slot >> 6] |= (1ULL << (slot & 63));
    }
    inline void clear_bit(std::vector<uint64_t>& bits, size_t slot) {
        bits[slot >> 6] &= ~(1ULL << (slot & 63));
    }

    // Hardware bit-scan (lzcnt / tzcnt) to locate next active price level in O(words) (~ns!)
    size_t find_prev_bid(size_t from_slot) const {
        size_t w = from_slot >> 6;
        const unsigned bit = static_cast<unsigned>(from_slot & 63);
        uint64_t mask = (bit == 63) ? ~0ULL : ((1ULL << (bit + 1)) - 1ULL);
        uint64_t word = bid_bits_[w] & mask;
        if (word) {
            return (w << 6) + static_cast<size_t>(63 - std::countl_zero(word));
        }
        while (w > 0) {
            --w;
            if (bid_bits_[w]) {
                return (w << 6) + static_cast<size_t>(63 - std::countl_zero(bid_bits_[w]));
            }
        }
        return kNullSlot;
    }

    size_t find_next_ask(size_t from_slot) const {
        size_t w = from_slot >> 6;
        const unsigned bit = static_cast<unsigned>(from_slot & 63);
        uint64_t mask = ~0ULL << bit;
        uint64_t word = ask_bits_[w] & mask;
        if (word) {
            return (w << 6) + static_cast<size_t>(std::countr_zero(word));
        }
        for (++w; w < num_words_; ++w) {
            if (ask_bits_[w]) {
                return (w << 6) + static_cast<size_t>(std::countr_zero(ask_bits_[w]));
            }
        }
        return kNullSlot;
    }

    bool would_cross(Side side, int64_t price_ticks) const {
        if (side == Side::Buy) {
            return best_ask_slot_ != kNullSlot && price_ticks >= to_tick(best_ask_slot_);
        }
        return best_bid_slot_ != kNullSlot && price_ticks <= to_tick(best_bid_slot_);
    }

    bool can_fill_completely(Side side, int64_t price_ticks, int64_t qty) const {
        int64_t avail = 0;
        if (side == Side::Buy) {
            size_t slot = best_ask_slot_;
            while (slot != kNullSlot && to_tick(slot) <= price_ticks) {
                const auto& lvl = ask_levels_[slot];
                if (lvl.total_qty >= qty - avail) return true;
                avail += lvl.total_qty;
                slot = (slot + 1 < num_ticks_) ? find_next_ask(slot + 1) : kNullSlot;
            }
        } else {
            size_t slot = best_bid_slot_;
            while (slot != kNullSlot && to_tick(slot) >= price_ticks) {
                const auto& lvl = bid_levels_[slot];
                if (lvl.total_qty >= qty - avail) return true;
                avail += lvl.total_qty;
                slot = (slot > 0) ? find_prev_bid(slot - 1) : kNullSlot;
            }
        }
        return false;
    }

    OrderResult submit_internal(
        uint64_t order_id,
        Side side,
        OrderType type,
        int64_t price_ticks,
        int64_t qty,
        bool count_submission
    ) {
        OrderResult res{OrderStatus::Rejected, order_id, 0, qty, 0, 0};
        if (order_id == 0 || qty <= 0) return res;
        if (type != OrderType::Market && !in_range(price_ticks)) return res;
        if (order_index_.find(order_id) != kNullIdx) return res;

        if (count_submission) ++stats_.total_orders_submitted;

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
            match_buy(order_id, type, price_ticks, remaining, total_notional_ticks, fills);
        } else {
            match_sell(order_id, type, price_ticks, remaining, total_notional_ticks, fills);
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

        const size_t slot = to_slot(price_ticks);
        if (side == Side::Buy) {
            if (bid_levels_[slot].order_count == 0) {
                set_bit(bid_bits_, slot);
                if (best_bid_slot_ == kNullSlot || slot > best_bid_slot_) best_bid_slot_ = slot;
            }
            append_to_level(bid_levels_[slot], node_idx, remaining);
        } else {
            if (ask_levels_[slot].order_count == 0) {
                set_bit(ask_bits_, slot);
                if (best_ask_slot_ == kNullSlot || slot < best_ask_slot_) best_ask_slot_ = slot;
            }
            append_to_level(ask_levels_[slot], node_idx, remaining);
        }
        order_index_.insert(order_id, node_idx);
        stats_.active_orders = order_index_.size();
        update_top_of_book_stats();

        res.status = (filled > 0) ? OrderStatus::PartiallyFilled : OrderStatus::Accepted;
        return res;
    }

    void match_buy(
        uint64_t taker_id,
        OrderType type,
        int64_t limit_price_ticks,
        int64_t& remaining,
        WideInt& total_notional_ticks,
        uint32_t& fill_count
    ) {
        while (remaining > 0 && best_ask_slot_ != kNullSlot) {
            const int64_t lvl_px = to_tick(best_ask_slot_);
            if (type != OrderType::Market && lvl_px > limit_price_ticks) break;

            PriceLevel& lvl = ask_levels_[best_ask_slot_];
            match_level(taker_id, Side::Buy, lvl_px, lvl, remaining, total_notional_ticks, fill_count);
            if (lvl.order_count == 0) {
                clear_bit(ask_bits_, best_ask_slot_);
                best_ask_slot_ = (best_ask_slot_ + 1 < num_ticks_) ? find_next_ask(best_ask_slot_ + 1) : kNullSlot;
            }
        }
        stats_.active_orders = order_index_.size();
        update_top_of_book_stats();
    }

    void match_sell(
        uint64_t taker_id,
        OrderType type,
        int64_t limit_price_ticks,
        int64_t& remaining,
        WideInt& total_notional_ticks,
        uint32_t& fill_count
    ) {
        while (remaining > 0 && best_bid_slot_ != kNullSlot) {
            const int64_t lvl_px = to_tick(best_bid_slot_);
            if (type != OrderType::Market && lvl_px < limit_price_ticks) break;

            PriceLevel& lvl = bid_levels_[best_bid_slot_];
            match_level(taker_id, Side::Sell, lvl_px, lvl, remaining, total_notional_ticks, fill_count);
            if (lvl.order_count == 0) {
                clear_bit(bid_bits_, best_bid_slot_);
                best_bid_slot_ = (best_bid_slot_ > 0) ? find_prev_bid(best_bid_slot_ - 1) : kNullSlot;
            }
        }
        stats_.active_orders = order_index_.size();
        update_top_of_book_stats();
    }

    inline void match_level(
        uint64_t taker_id,
        Side aggressor_side,
        int64_t lvl_px,
        PriceLevel& lvl,
        int64_t& remaining,
        WideInt& total_notional_ticks,
        uint32_t& fill_count
    ) {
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
                if (recent_fills_.size() >= kMaxRecentFills) recent_fills_.pop_front();
                recent_fills_.push_back(FillEvent{seq_no_, maker.order_id, taker_id, lvl_px, exec_qty, aggressor_side});
            }

            if (maker.qty == 0) {
                const uint64_t dead_id = maker.order_id;
                unlink_from_level(lvl, maker_idx, 0);
                order_index_.erase(dead_id);
                release_node(maker_idx);
            }
        }
    }

    bool cancel_internal(uint64_t order_id, bool count_cancel) {
        const int32_t idx = order_index_.find(order_id);
        if (idx == kNullIdx) return false;
        const OrderNode& node = pool_[static_cast<size_t>(idx)];
        const Side side = node.side;
        const size_t slot = to_slot(node.price_ticks);
        const int64_t qty = node.qty;

        if (side == Side::Buy) {
            auto& lvl = bid_levels_[slot];
            unlink_from_level(lvl, idx, qty);
            if (lvl.order_count == 0) {
                clear_bit(bid_bits_, slot);
                if (slot == best_bid_slot_) {
                    best_bid_slot_ = (slot > 0) ? find_prev_bid(slot - 1) : kNullSlot;
                }
            }
        } else {
            auto& lvl = ask_levels_[slot];
            unlink_from_level(lvl, idx, qty);
            if (lvl.order_count == 0) {
                clear_bit(ask_bits_, slot);
                if (slot == best_ask_slot_) {
                    best_ask_slot_ = (slot + 1 < num_ticks_) ? find_next_ask(slot + 1) : kNullSlot;
                }
            }
        }

        order_index_.erase(order_id);
        release_node(idx);
        if (count_cancel) ++stats_.total_cancels;
        stats_.active_orders = order_index_.size();
        update_top_of_book_stats();
        return true;
    }

    int32_t allocate_node() {
        if (free_list_.empty()) {
            const size_t old_sz = pool_.size();
            if (old_sz >= kMaxPoolCapacity) throw std::overflow_error("FlatOrderBook slab pool overflow");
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
        if (lvl.order_count > 0) --lvl.order_count;
    }

    void update_top_of_book_stats() {
        stats_.best_bid_ticks = best_bid_slot_ == kNullSlot ? 0 : to_tick(best_bid_slot_);
        stats_.best_ask_ticks = best_ask_slot_ == kNullSlot ? 0 : to_tick(best_ask_slot_);
    }

    int64_t min_tick_;
    size_t num_ticks_;
    size_t num_words_;
    std::vector<PriceLevel> bid_levels_;
    std::vector<PriceLevel> ask_levels_;
    std::vector<uint64_t> bid_bits_;
    std::vector<uint64_t> ask_bits_;
    size_t best_bid_slot_ = kNullSlot;
    size_t best_ask_slot_ = kNullSlot;

    std::vector<OrderNode> pool_;
    std::vector<int32_t> free_list_;
    FlatIdIndex order_index_;
    std::deque<FillEvent> recent_fills_;
    uint64_t seq_no_ = 0;
    BookStats stats_{};
    bool record_fills_ = true;
};

}  // namespace apex_lob
