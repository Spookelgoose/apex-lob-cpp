#pragma once

#include <algorithm>
#include <cctype>
#include <cmath>
#include <cstdint>
#include <fstream>
#include <queue>
#include <sstream>
#include <stdexcept>
#include <string>
#include <vector>

#include "types.hpp"

namespace apex_lob {

enum class TapeKind : uint8_t { Quote = 0, Trade = 1 };

struct TapeEvent {
    int64_t ts_us;
    TapeKind kind;
    Side side;
    int64_t price_ticks;
    int64_t qty_lots;
};

struct LatencySimConfig {
    int64_t md_latency_us = 0;             // Exchange -> Strategy market-data propagation delay (>= 0)
    int64_t oe_latency_us = 0;             // Strategy -> Exchange order-entry / cancel delay (>= 0)
    int64_t quote_qty_lots = 250;          // Passive quote size in lots (e.g., 250 * 0.0001 = 0.025 BTC)
    int64_t max_inventory_lots = 1500;
    double gamma = 0.004;                  // Avellaneda-Stoikov inventory skew coefficient (ticks per lot)
    double half_spread_ticks = 1.0;        // Base half-spread around reservation price (ticks)
    int64_t markout_horizon_us = 5000000;  // 5-second post-fill adverse-selection markout horizon
    double tick_size_usd = 0.10;           // $0.10 per tick (BTC-USDT)
    double lot_size_base = 0.0001;         // 0.0001 BTC per lot
};

struct ReplayFill {
    int64_t ts_us;
    Side side;
    int64_t price_ticks;
    int64_t qty_lots;
    double mid_at_fill_ticks;
    bool cancel_race_pickoff;
};

struct LatencySimResult {
    int64_t md_latency_us = 0;
    int64_t oe_latency_us = 0;
    int64_t rtt_us = 0;
    uint64_t total_fills = 0;
    uint64_t filled_lots = 0;
    uint64_t cancel_race_pickoffs = 0;
    uint64_t cancels_sent = 0;
    uint64_t cancels_succeeded = 0;
    uint64_t cancels_too_late = 0;
    uint64_t post_only_rejects = 0;
    uint64_t markout_fills_counted = 0;
    int64_t final_inventory_lots = 0;
    int64_t max_abs_inventory_lots = 0;
    double mtm_pnl_usd = 0.0;
    double avg_spread_capture_bps = 0.0;
    double avg_markout_bps = 0.0;
    double pickoff_rate_pct = 0.0;
};

inline std::string trim_ascii(const std::string& s) {
    size_t start = 0;
    while (start < s.size() && std::isspace(static_cast<unsigned char>(s[start]))) ++start;
    size_t end = s.size();
    while (end > start && std::isspace(static_cast<unsigned char>(s[end - 1]))) --end;
    return s.substr(start, end - start);
}

inline std::vector<TapeEvent> load_tape_csv(const std::string& path) {
    std::ifstream in(path);
    if (!in.is_open()) {
        throw std::runtime_error("Failed to open L2 tape CSV: " + path);
    }
    std::vector<TapeEvent> events;
    std::string line;
    bool header = true;
    while (std::getline(in, line)) {
        if (!line.empty() && line.back() == '\r') line.pop_back();
        if (trim_ascii(line).empty()) continue;
        if (header) {
            header = false;
            if (line.find("ts_us") != std::string::npos) continue;
        }
        std::stringstream ss(line);
        std::string tok;
        std::vector<std::string> cols;
        while (std::getline(ss, tok, ',')) cols.push_back(trim_ascii(tok));
        if (cols.size() < 5) continue;

        const std::string& kind_s = cols[1];
        const std::string& side_s = cols[2];
        if ((kind_s != "Q" && kind_s != "T") || (side_s != "B" && side_s != "S")) {
            continue;
        }
        try {
            TapeEvent ev{};
            ev.ts_us = std::stoll(cols[0]);
            ev.kind = (kind_s == "Q") ? TapeKind::Quote : TapeKind::Trade;
            ev.side = (side_s == "B") ? Side::Buy : Side::Sell;
            ev.price_ticks = std::stoll(cols[3]);
            ev.qty_lots = std::stoll(cols[4]);
            if (ev.price_ticks > 0 && ev.qty_lots > 0) {
                events.push_back(ev);
            }
        } catch (const std::exception&) {
            continue;  // skip malformed numeric row safely
        }
    }
    std::stable_sort(events.begin(), events.end(), [](const TapeEvent& a, const TapeEvent& b) {
        if (a.ts_us != b.ts_us) return a.ts_us < b.ts_us;
        return static_cast<uint8_t>(a.kind) < static_cast<uint8_t>(b.kind);
    });
    return events;
}

class LatencyReplayEngine {
public:
    explicit LatencyReplayEngine(LatencySimConfig cfg) : cfg_(cfg) {
        if (cfg_.md_latency_us < 0 || cfg_.oe_latency_us < 0) {
            throw std::invalid_argument("Latencies md_latency_us and oe_latency_us must be non-negative.");
        }
        if (cfg_.quote_qty_lots <= 0 || cfg_.max_inventory_lots <= 0) {
            throw std::invalid_argument("quote_qty_lots and max_inventory_lots must be positive.");
        }
    }

    LatencySimResult run(const std::vector<TapeEvent>& raw_tape) {
        LatencySimResult res{};
        res.md_latency_us = cfg_.md_latency_us;
        res.oe_latency_us = cfg_.oe_latency_us;
        res.rtt_us = cfg_.md_latency_us + cfg_.oe_latency_us;
        if (raw_tape.empty()) return res;

        // Defensively filter invalid rows and enforce strict (ts_us, kind) ordering for atomic BBO coalescing
        std::vector<TapeEvent> tape;
        tape.reserve(raw_tape.size());
        for (const auto& ev : raw_tape) {
            if (ev.price_ticks > 0 && ev.qty_lots > 0) {
                tape.push_back(ev);
            }
        }
        if (tape.empty()) return res;
        std::stable_sort(tape.begin(), tape.end(), [](const TapeEvent& a, const TapeEvent& b) {
            if (a.ts_us != b.ts_us) return a.ts_us < b.ts_us;
            return static_cast<uint8_t>(a.kind) < static_cast<uint8_t>(b.kind);
        });

        enum class SimEvtType : uint8_t {
            ExchBBO = 0,
            ExchTrade = 1,
            ExchCancel = 2,
            ExchSubmit = 3,
            StratBBO = 4,
            StratTrade = 5,
            StratFillAck = 6,
            StratOrderReject = 7,
            StratOrderAccept = 8,
            StratCancelAck = 9,
        };

        struct SimEvent {
            int64_t ts_us;
            uint64_t seq;
            SimEvtType type;
            Side side;
            int64_t bid_px;   // For BBO: bid_px; for Order/Trade: price_ticks; for FillAck: fully_filled (0/1)
            int64_t bid_qty;  // For BBO: bid_qty; for Order/Trade/FillAck: qty_lots
            int64_t ask_px;   // For BBO: ask_px (0 if unchanged)
            int64_t ask_qty;  // For BBO: ask_qty
            uint64_t order_id;

            bool operator>(const SimEvent& o) const {
                if (ts_us != o.ts_us) return ts_us > o.ts_us;
                return seq > o.seq;
            }
        };

        struct RestingQuote {
            bool active = false;
            uint64_t order_id = 0;
            Side side = Side::Buy;
            int64_t price_ticks = 0;
            int64_t remaining_lots = 0;
            int64_t queue_ahead_lots = 0;
            bool behind_bbo = false;       // Placed deeper than BBO -> inherits real depth when BBO retreats to this level
            bool cancel_in_flight = false; // Telemetry-only flag for cancel-vs-fill race tracking
        };

        // Coalesce simultaneous Quote (Buy + Sell) rows at identical ts_us into ONE atomic ExchBBO event
        std::priority_queue<SimEvent, std::vector<SimEvent>, std::greater<SimEvent>> pq;
        uint64_t seq = 1;
        for (size_t i = 0; i < tape.size(); ) {
            if (tape[i].kind == TapeKind::Quote) {
                const int64_t ts = tape[i].ts_us;
                int64_t b_px = 0, b_qty = 0, a_px = 0, a_qty = 0;
                while (i < tape.size() && tape[i].kind == TapeKind::Quote && tape[i].ts_us == ts) {
                    if (tape[i].side == Side::Buy) {
                        b_px = tape[i].price_ticks;
                        b_qty = tape[i].qty_lots;
                    } else {
                        a_px = tape[i].price_ticks;
                        a_qty = tape[i].qty_lots;
                    }
                    ++i;
                }
                pq.push(SimEvent{ts, seq++, SimEvtType::ExchBBO, Side::Buy, b_px, b_qty, a_px, a_qty, 0});
            } else {
                const auto& ev = tape[i++];
                pq.push(SimEvent{ev.ts_us, seq++, SimEvtType::ExchTrade, ev.side, ev.price_ticks, ev.qty_lots, 0, 0, 0});
            }
        }

        // Exchange true state
        int64_t exch_bid_px = 0, exch_bid_qty = 0;
        int64_t exch_ask_px = 0, exch_ask_qty = 0;
        RestingQuote exch_bid{}, exch_ask{};

        // Strategy delayed state (100% strictly causal: NEVER reads any exch_* variable!)
        int64_t strat_bid_px = 0, strat_ask_px = 0;
        int64_t strat_inv_lots = 0;
        uint64_t strat_bid_id = 0, strat_ask_id = 0;
        int64_t strat_bid_px_sent = 0, strat_ask_px_sent = 0;
        bool strat_bid_pending = false, strat_ask_pending = false;
        bool strat_bid_cancel_pending = false, strat_ask_cancel_pending = false;
        uint64_t next_oid = 1;

        // Accounting & mid-price timeline for exact zero-order-hold post-fill markout
        int64_t true_inv_lots = 0;
        double cash_ticks_lots = 0.0;
        std::vector<ReplayFill> fills;
        std::vector<std::pair<int64_t, double>> mid_timeline;
        mid_timeline.reserve(tape.size());

        auto safe_mid = [](int64_t b, int64_t a) -> double {
            return 0.5 * (static_cast<double>(b) + static_cast<double>(a));
        };

        auto record_mid = [&](int64_t ts) {
            if (exch_bid_px > 0 && exch_ask_px > 0 && exch_bid_px < exch_ask_px) {
                const double m = safe_mid(exch_bid_px, exch_ask_px);
                if (mid_timeline.empty() || mid_timeline.back().first != ts) {
                    mid_timeline.emplace_back(ts, m);
                } else {
                    mid_timeline.back().second = m;
                }
            }
        };

        auto current_exch_mid = [&]() -> double {
            if (exch_bid_px > 0 && exch_ask_px > 0) {
                return safe_mid(exch_bid_px, exch_ask_px);
            }
            return exch_bid_px > 0 ? static_cast<double>(exch_bid_px) : static_cast<double>(exch_ask_px);
        };

        auto execute_passive_fill = [&](RestingQuote& q, int64_t fill_lots, int64_t ts_us, bool price_through) {
            if (!q.active || fill_lots <= 0) return;
            const int64_t exec = std::min(fill_lots, q.remaining_lots);
            if (exec <= 0) return;

            const bool was_pickoff = q.cancel_in_flight || price_through;
            q.remaining_lots -= exec;
            if (q.side == Side::Buy) {
                true_inv_lots += exec;
                cash_ticks_lots -= static_cast<double>(q.price_ticks) * static_cast<double>(exec);
            } else {
                true_inv_lots -= exec;
                cash_ticks_lots += static_cast<double>(q.price_ticks) * static_cast<double>(exec);
            }
            res.max_abs_inventory_lots = std::max(res.max_abs_inventory_lots, std::abs(true_inv_lots));
            ++res.total_fills;
            res.filled_lots += static_cast<uint64_t>(exec);
            if (was_pickoff) ++res.cancel_race_pickoffs;

            fills.push_back(ReplayFill{ts_us, q.side, q.price_ticks, exec, current_exch_mid(), was_pickoff});
            const uint64_t filled_oid = q.order_id;
            const Side filled_side = q.side;
            const bool fully_filled = (q.remaining_lots == 0);
            if (fully_filled) {
                q.active = false;
            }
            pq.push(SimEvent{
                ts_us + cfg_.md_latency_us,
                seq++,
                SimEvtType::StratFillAck,
                filled_side,
                fully_filled ? 1 : 0,
                exec,
                0,
                0,
                filled_oid,
            });
        };

        auto strategy_update = [&](int64_t now_us) {
            if (strat_bid_px <= 0 || strat_ask_px <= 0 || strat_bid_px >= strat_ask_px) return;
            const double obs_mid = safe_mid(strat_bid_px, strat_ask_px);
            const double r = obs_mid - static_cast<double>(strat_inv_lots) * cfg_.gamma;
            int64_t tgt_bid = static_cast<int64_t>(std::floor(r - cfg_.half_spread_ticks));
            int64_t tgt_ask = static_cast<int64_t>(std::ceil(r + cfg_.half_spread_ticks));
            tgt_bid = std::min(tgt_bid, strat_bid_px);
            tgt_ask = std::max(tgt_ask, strat_ask_px);
            if (tgt_bid >= tgt_ask) {
                tgt_bid = strat_bid_px;
                tgt_ask = strat_ask_px;
            }

            const bool want_bid = strat_inv_lots < cfg_.max_inventory_lots;
            const bool want_ask = strat_inv_lots > -cfg_.max_inventory_lots;

            // Manage Bid Quote
            const bool bid_needs_cancel =
                strat_bid_id != 0 && !strat_bid_pending && !strat_bid_cancel_pending &&
                (!want_bid || strat_bid_px_sent != tgt_bid);
            if (bid_needs_cancel) {
                ++res.cancels_sent;
                strat_bid_cancel_pending = true;
                if (exch_bid.active && exch_bid.order_id == strat_bid_id) {
                    exch_bid.cancel_in_flight = true;  // telemetry-only cancel-race detector
                }
                pq.push(SimEvent{now_us + cfg_.oe_latency_us, seq++, SimEvtType::ExchCancel, Side::Buy, 0, 0, 0, 0, strat_bid_id});
            }
            if (want_bid && strat_bid_id == 0 && !strat_bid_pending && !strat_bid_cancel_pending) {
                const uint64_t oid = next_oid++;
                strat_bid_id = oid;
                strat_bid_px_sent = tgt_bid;
                strat_bid_pending = true;
                pq.push(SimEvent{now_us + cfg_.oe_latency_us, seq++, SimEvtType::ExchSubmit, Side::Buy, tgt_bid, cfg_.quote_qty_lots, 0, 0, oid});
            }

            // Manage Ask Quote
            const bool ask_needs_cancel =
                strat_ask_id != 0 && !strat_ask_pending && !strat_ask_cancel_pending &&
                (!want_ask || strat_ask_px_sent != tgt_ask);
            if (ask_needs_cancel) {
                ++res.cancels_sent;
                strat_ask_cancel_pending = true;
                if (exch_ask.active && exch_ask.order_id == strat_ask_id) {
                    exch_ask.cancel_in_flight = true;  // telemetry-only cancel-race detector
                }
                pq.push(SimEvent{now_us + cfg_.oe_latency_us, seq++, SimEvtType::ExchCancel, Side::Sell, 0, 0, 0, 0, strat_ask_id});
            }
            if (want_ask && strat_ask_id == 0 && !strat_ask_pending && !strat_ask_cancel_pending) {
                const uint64_t oid = next_oid++;
                strat_ask_id = oid;
                strat_ask_px_sent = tgt_ask;
                strat_ask_pending = true;
                pq.push(SimEvent{now_us + cfg_.oe_latency_us, seq++, SimEvtType::ExchSubmit, Side::Sell, tgt_ask, cfg_.quote_qty_lots, 0, 0, oid});
            }
        };

        while (!pq.empty()) {
            const SimEvent ev = pq.top();
            pq.pop();

            switch (ev.type) {
                case SimEvtType::ExchBBO: {
                    if (ev.bid_px > 0) {
                        exch_bid_px = ev.bid_px;
                        exch_bid_qty = ev.bid_qty;
                    }
                    if (ev.ask_px > 0) {
                        exch_ask_px = ev.ask_px;
                        exch_ask_qty = ev.ask_qty;
                    }
                    record_mid(ev.ts_us);
                    // Push StratBBO BEFORE execute_passive_fill so at 0us latency StratBBO arrives
                    // ahead of StratFillAck and the strategy re-quotes against the updated BBO.
                    pq.push(SimEvent{
                        ev.ts_us + cfg_.md_latency_us,
                        seq++,
                        SimEvtType::StratBBO,
                        Side::Buy,
                        exch_bid_px,
                        exch_bid_qty,
                        exch_ask_px,
                        exch_ask_qty,
                        0,
                    });
                    // True matching-engine crossing & FIFO queue invariants:
                    // - Resting Bid swept ONLY if Best Ask <= our Bid price.
                    // - If Best Bid dropped strictly below our Bid (rival cancels), zero real depth remains ahead of us!
                    // - If our Bid was placed behind BBO and Best Bid now retreats to our price, inherit real top depth (no queue-jumping!).
                    if (exch_bid.active) {
                        if (exch_ask_px > 0 && exch_ask_px <= exch_bid.price_ticks) {
                            exch_bid.behind_bbo = false;
                            execute_passive_fill(exch_bid, exch_bid.remaining_lots, ev.ts_us, /*price_through=*/true);
                        } else if (exch_bid_px > 0 && exch_bid_px < exch_bid.price_ticks) {
                            exch_bid.queue_ahead_lots = 0;
                            exch_bid.behind_bbo = false;
                        } else if (exch_bid_px == exch_bid.price_ticks) {
                            if (exch_bid.behind_bbo) {
                                exch_bid.queue_ahead_lots = exch_bid_qty;
                                exch_bid.behind_bbo = false;
                            } else {
                                exch_bid.queue_ahead_lots = std::min(exch_bid.queue_ahead_lots, exch_bid_qty);
                            }
                        }
                    }
                    if (exch_ask.active) {
                        if (exch_bid_px > 0 && exch_bid_px >= exch_ask.price_ticks) {
                            exch_ask.behind_bbo = false;
                            execute_passive_fill(exch_ask, exch_ask.remaining_lots, ev.ts_us, /*price_through=*/true);
                        } else if (exch_ask_px > exch_ask.price_ticks) {
                            exch_ask.queue_ahead_lots = 0;
                            exch_ask.behind_bbo = false;
                        } else if (exch_ask_px == exch_ask.price_ticks) {
                            if (exch_ask.behind_bbo) {
                                exch_ask.queue_ahead_lots = exch_ask_qty;
                                exch_ask.behind_bbo = false;
                            } else {
                                exch_ask.queue_ahead_lots = std::min(exch_ask.queue_ahead_lots, exch_ask_qty);
                            }
                        }
                    }
                    break;
                }

                case SimEvtType::ExchTrade: {
                    const int64_t trade_px = ev.bid_px;
                    const int64_t trade_qty = ev.bid_qty;
                    if (trade_qty <= 0) break;
                    if (ev.side == Side::Sell && exch_bid.active) {
                        if (trade_px < exch_bid.price_ticks) {
                            exch_bid.behind_bbo = false;
                            execute_passive_fill(exch_bid, exch_bid.remaining_lots, ev.ts_us, /*price_through=*/true);
                        } else if (trade_px == exch_bid.price_ticks && !exch_bid.behind_bbo) {
                            if (trade_qty <= exch_bid.queue_ahead_lots) {
                                exch_bid.queue_ahead_lots -= trade_qty;
                            } else {
                                const int64_t overflow = trade_qty - exch_bid.queue_ahead_lots;
                                exch_bid.queue_ahead_lots = 0;
                                execute_passive_fill(exch_bid, overflow, ev.ts_us, /*price_through=*/false);
                            }
                        }
                    } else if (ev.side == Side::Buy && exch_ask.active) {
                        if (trade_px > exch_ask.price_ticks) {
                            exch_ask.behind_bbo = false;
                            execute_passive_fill(exch_ask, exch_ask.remaining_lots, ev.ts_us, /*price_through=*/true);
                        } else if (trade_px == exch_ask.price_ticks && !exch_ask.behind_bbo) {
                            if (trade_qty <= exch_ask.queue_ahead_lots) {
                                exch_ask.queue_ahead_lots -= trade_qty;
                            } else {
                                const int64_t overflow = trade_qty - exch_ask.queue_ahead_lots;
                                exch_ask.queue_ahead_lots = 0;
                                execute_passive_fill(exch_ask, overflow, ev.ts_us, /*price_through=*/false);
                            }
                        }
                    }
                    pq.push(SimEvent{ev.ts_us + cfg_.md_latency_us, seq++, SimEvtType::StratTrade, ev.side, trade_px, trade_qty, 0, 0, 0});
                    break;
                }

                case SimEvtType::ExchCancel: {
                    RestingQuote& q = (ev.side == Side::Buy) ? exch_bid : exch_ask;
                    if (q.active && q.order_id == ev.order_id) {
                        q.active = false;
                        q.cancel_in_flight = false;
                        ++res.cancels_succeeded;
                    } else {
                        ++res.cancels_too_late;
                    }
                    pq.push(SimEvent{ev.ts_us + cfg_.md_latency_us, seq++, SimEvtType::StratCancelAck, ev.side, 0, 0, 0, 0, ev.order_id});
                    break;
                }

                case SimEvtType::ExchSubmit: {
                    const int64_t px = ev.bid_px;
                    const int64_t qty = ev.bid_qty;
                    if (ev.side == Side::Buy) {
                        if (exch_ask_px > 0 && px >= exch_ask_px) {
                            ++res.post_only_rejects;
                            pq.push(SimEvent{ev.ts_us + cfg_.md_latency_us, seq++, SimEvtType::StratOrderReject, Side::Buy, 0, 0, 0, 0, ev.order_id});
                            break;
                        }
                        const int64_t ahead = (px == exch_bid_px) ? exch_bid_qty : 0;
                        const bool behind = (exch_bid_px > 0 && px < exch_bid_px);
                        exch_bid = RestingQuote{true, ev.order_id, Side::Buy, px, qty, ahead, behind, false};
                        pq.push(SimEvent{ev.ts_us + cfg_.md_latency_us, seq++, SimEvtType::StratOrderAccept, Side::Buy, px, qty, 0, 0, ev.order_id});
                    } else {
                        if (exch_bid_px > 0 && px <= exch_bid_px) {
                            ++res.post_only_rejects;
                            pq.push(SimEvent{ev.ts_us + cfg_.md_latency_us, seq++, SimEvtType::StratOrderReject, Side::Sell, 0, 0, 0, 0, ev.order_id});
                            break;
                        }
                        const int64_t ahead = (px == exch_ask_px) ? exch_ask_qty : 0;
                        const bool behind = (exch_ask_px > 0 && px > exch_ask_px);
                        exch_ask = RestingQuote{true, ev.order_id, Side::Sell, px, qty, ahead, behind, false};
                        pq.push(SimEvent{ev.ts_us + cfg_.md_latency_us, seq++, SimEvtType::StratOrderAccept, Side::Sell, px, qty, 0, 0, ev.order_id});
                    }
                    break;
                }

                case SimEvtType::StratOrderAccept: {
                    if (ev.side == Side::Buy && strat_bid_id == ev.order_id) {
                        strat_bid_pending = false;
                    } else if (ev.side == Side::Sell && strat_ask_id == ev.order_id) {
                        strat_ask_pending = false;
                    }
                    break;
                }

                case SimEvtType::StratOrderReject: {
                    if (ev.side == Side::Buy && strat_bid_id == ev.order_id) {
                        strat_bid_id = 0;
                        strat_bid_pending = false;
                    } else if (ev.side == Side::Sell && strat_ask_id == ev.order_id) {
                        strat_ask_id = 0;
                        strat_ask_pending = false;
                    }
                    break;
                }

                case SimEvtType::StratCancelAck: {
                    if (ev.side == Side::Buy && strat_bid_id == ev.order_id) {
                        strat_bid_id = 0;
                        strat_bid_cancel_pending = false;
                    } else if (ev.side == Side::Sell && strat_ask_id == ev.order_id) {
                        strat_ask_id = 0;
                        strat_ask_cancel_pending = false;
                    }
                    break;
                }

                case SimEvtType::StratFillAck: {
                    if (ev.side == Side::Buy) {
                        strat_inv_lots += ev.bid_qty;
                        if (ev.bid_px == 1 && strat_bid_id == ev.order_id) {
                            strat_bid_id = 0;
                            strat_bid_pending = false;
                            strat_bid_cancel_pending = false;
                        }
                    } else {
                        strat_inv_lots -= ev.bid_qty;
                        if (ev.bid_px == 1 && strat_ask_id == ev.order_id) {
                            strat_ask_id = 0;
                            strat_ask_pending = false;
                            strat_ask_cancel_pending = false;
                        }
                    }
                    break;
                }

                case SimEvtType::StratBBO: {
                    if (ev.bid_px > 0) strat_bid_px = ev.bid_px;
                    if (ev.ask_px > 0) strat_ask_px = ev.ask_px;
                    break;
                }

                case SimEvtType::StratTrade: {
                    break;
                }
            }

            // Coalesce same-timestamp strategy-inbound notifications so StratFillAck clears
            // filled order IDs before strategy_update() runs (eliminates phantom 0us ExchCancels).
            auto is_strat_evt = [](SimEvtType t) {
                return t == SimEvtType::StratOrderAccept || t == SimEvtType::StratOrderReject ||
                       t == SimEvtType::StratCancelAck || t == SimEvtType::StratFillAck ||
                       t == SimEvtType::StratBBO || t == SimEvtType::StratTrade;
            };
            if (is_strat_evt(ev.type)) {
                if (pq.empty() || pq.top().ts_us > ev.ts_us || !is_strat_evt(pq.top().type)) {
                    strategy_update(ev.ts_us);
                }
            }
        }

        const double final_mid = mid_timeline.empty() ? current_exch_mid() : mid_timeline.back().second;
        const double mtm_ticks_lots = cash_ticks_lots + static_cast<double>(true_inv_lots) * final_mid;
        res.final_inventory_lots = true_inv_lots;
        res.mtm_pnl_usd = mtm_ticks_lots * cfg_.tick_size_usd * cfg_.lot_size_base;

        double spread_num = 0.0;
        double markout_num = 0.0;
        double markout_den = 0.0;
        double spread_den = 0.0;
        const int64_t tape_end_ts = mid_timeline.empty() ? 0 : mid_timeline.back().first;

        for (const auto& f : fills) {
            if (f.mid_at_fill_ticks <= 0.0) continue;
            const double sign = (f.side == Side::Buy) ? 1.0 : -1.0;
            const double w = static_cast<double>(f.qty_lots);
            const double cap_bps = ((f.mid_at_fill_ticks - static_cast<double>(f.price_ticks)) * sign / f.mid_at_fill_ticks) * 10000.0;
            spread_num += cap_bps * w;
            spread_den += w;

            // Strictly zero-order-hold prevailing mid at target_ts (upper_bound -> prev);
            // skip fills whose full markout_horizon_us extends beyond the end of the recorded tape.
            const int64_t target_ts = f.ts_us + cfg_.markout_horizon_us;
            if (!mid_timeline.empty() && target_ts <= tape_end_ts) {
                auto it = std::upper_bound(
                    mid_timeline.begin(),
                    mid_timeline.end(),
                    target_ts,
                    [](int64_t t, const std::pair<int64_t, double>& p) { return t < p.first; }
                );
                if (it != mid_timeline.begin()) {
                    const double fut_mid = std::prev(it)->second;
                    const double mo_bps = ((fut_mid - static_cast<double>(f.price_ticks)) * sign / f.mid_at_fill_ticks) * 10000.0;
                    markout_num += mo_bps * w;
                    markout_den += w;
                    ++res.markout_fills_counted;
                }
            }
        }

        if (spread_den > 0.0) res.avg_spread_capture_bps = spread_num / spread_den;
        if (markout_den > 0.0) res.avg_markout_bps = markout_num / markout_den;
        if (res.total_fills > 0) {
            res.pickoff_rate_pct = 100.0 * static_cast<double>(res.cancel_race_pickoffs) / static_cast<double>(res.total_fills);
        }
        return res;
    }

private:
    LatencySimConfig cfg_;
};

}  // namespace apex_lob
