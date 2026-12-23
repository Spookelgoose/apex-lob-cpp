#include <iomanip>
#include <iostream>
#include <string>
#include <vector>

#include "apex_lob/latency_sim.hpp"

using namespace apex_lob;

int main(int argc, char** argv) {
    const std::string csv_path = (argc >= 2) ? argv[1] : "data/okx_btc_usdt_l2_sample.csv";
    std::vector<TapeEvent> tape;
    try {
        tape = load_tape_csv(csv_path);
    } catch (const std::exception& ex) {
        std::cerr << "Error loading tape: " << ex.what() << "\n";
        return 1;
    }
    if (tape.empty()) {
        std::cerr << "No events loaded from " << csv_path << "\n";
        return 1;
    }

    const double span_sec = static_cast<double>(tape.back().ts_us - tape.front().ts_us) / 1e6;
    size_t n_q = 0, n_t = 0;
    for (const auto& e : tape) {
        if (e.kind == TapeKind::Quote) ++n_q;
        else ++n_t;
    }

    std::cout << "=== ApexLOB v1.0 Real Exchange L2 Tick Replay & Latency-Race Sweep ===\n";
    std::cout << "Tape      : " << csv_path << " (" << tape.size() << " events: " << n_q
              << " L2 quotes, " << n_t << " trades | span " << std::fixed << std::setprecision(2)
              << span_sec << " s)\n\n";

    std::cout << std::left << std::setw(14) << "One-Way / RTT"
              << std::right << std::setw(8) << "Fills"
              << std::setw(10) << "PickOffs"
              << std::setw(10) << "PickOff%"
              << std::setw(12) << "CancelLate"
              << std::setw(12) << "PO Reject"
              << std::setw(13) << "Markout(bps)"
              << std::setw(13) << "MtM PnL($)"
              << "\n";
    std::cout << std::string(92, '-') << "\n";

    // Sweep one-way latency (MD = OE = lat_us, so RTT = 2 * lat_us):
    // Colocation (0us) -> Cross-Connect (500us) -> HK Fiber (5ms) -> Cloud VM (25ms) -> Retail API (100ms, 250ms)
    const std::vector<int64_t> one_way_us = {0, 500, 5000, 25000, 100000, 250000};
    for (int64_t lat : one_way_us) {
        LatencySimConfig cfg{};
        cfg.md_latency_us = lat;
        cfg.oe_latency_us = lat;
        cfg.half_spread_ticks = 3.0;  // $0.30 passive half-spread around reservation price
        LatencyReplayEngine eng(cfg);
        auto r = eng.run(tape);

        std::string label;
        if (lat == 0) label = "0us / 0us";
        else if (lat < 1000) label = std::to_string(lat) + "us / " + std::to_string(lat * 2) + "us";
        else label = std::to_string(lat / 1000) + "ms / " + std::to_string((lat * 2) / 1000) + "ms";

        std::cout << std::left << std::setw(14) << label
                  << std::right << std::setw(8) << r.total_fills
                  << std::setw(10) << r.cancel_race_pickoffs
                  << std::setw(9) << std::fixed << std::setprecision(1) << r.pickoff_rate_pct << "%"
                  << std::setw(12) << r.cancels_too_late
                  << std::setw(12) << r.post_only_rejects
                  << std::setw(13) << std::showpos << std::setprecision(2) << r.avg_markout_bps
                  << std::setw(13) << std::showpos << std::setprecision(2) << r.mtm_pnl_usd
                  << std::noshowpos << "\n";
    }
    return 0;
}
