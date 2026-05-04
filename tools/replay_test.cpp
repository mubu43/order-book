#include "matching_engine.h"
#include <chrono>
#include <cstdio>
#include <cstring>
#include <cstdlib>
#include <fstream>
#include <vector>

/// Replay tool: reads a binary order file and verifies deterministic output.
/// Runs the same order sequence N times and asserts bit-identical trades.
/// Used to prove the matching engine is fully deterministic.

void print_usage(const char* argv0) {
    std::printf("Usage: %s -f <order_file.bin> [options]\n", argv0);
    std::printf("  -f <file>    Binary order file (from order_generator -o)\n");
    std::printf("  -r <runs>    Number of replay runs (default: 10)\n");
    std::printf("  -v           Verbose: print each trade\n");
    std::printf("  -h           Show help\n");
    std::printf("\nThis tool verifies deterministic execution:\n");
    std::printf("  Same orders → same trades (bit-identical), every time.\n");
}

struct ReplayResult {
    uint64_t trades_count;
    uint64_t total_volume;
    std::vector<hft::TradeMessage> trades;
    double elapsed_s;
};

ReplayResult run_replay(const std::vector<hft::OrderMessage>& orders, bool collect_trades) {
    ReplayResult result{};
    hft::MatchingEngine engine;

    if (collect_trades) {
        // Collect all trades
        engine.set_trade_callback(nullptr); // Use recent_trades instead
    }

    auto start = std::chrono::steady_clock::now();

    for (const auto& msg : orders) {
        engine.process_order(msg);
    }

    auto end = std::chrono::steady_clock::now();
    result.elapsed_s = std::chrono::duration<double>(end - start).count();
    result.trades_count = engine.stats().trades_executed;
    result.total_volume = engine.stats().total_volume;

    if (collect_trades) {
        result.trades = engine.recent_trades();
    }

    return result;
}

int main(int argc, char* argv[]) {
    const char* filename = nullptr;
    int num_runs = 10;
    bool verbose = false;

    for (int i = 1; i < argc; ++i) {
        if (std::strcmp(argv[i], "-f") == 0 && i + 1 < argc) {
            filename = argv[++i];
        } else if (std::strcmp(argv[i], "-r") == 0 && i + 1 < argc) {
            num_runs = std::atoi(argv[++i]);
        } else if (std::strcmp(argv[i], "-v") == 0) {
            verbose = true;
        } else if (std::strcmp(argv[i], "-h") == 0 || std::strcmp(argv[i], "--help") == 0) {
            print_usage(argv[0]);
            return 0;
        }
    }

    if (!filename) {
        std::fprintf(stderr, "Error: -f <file> is required\n\n");
        print_usage(argv[0]);
        return 1;
    }

    std::printf("╔══════════════════════════════════════════════════════════╗\n");
    std::printf("║     Determinism Replay Test                              ║\n");
    std::printf("╚══════════════════════════════════════════════════════════╝\n");
    std::printf("  File: %s\n", filename);
    std::printf("  Runs: %d\n", num_runs);

    // Read order file
    std::ifstream infile(filename, std::ios::binary);
    if (!infile) {
        std::fprintf(stderr, "Error: cannot open %s\n", filename);
        return 1;
    }

    uint64_t count;
    infile.read(reinterpret_cast<char*>(&count), sizeof(count));

    std::vector<hft::OrderMessage> orders(count);
    infile.read(reinterpret_cast<char*>(orders.data()),
                sizeof(hft::OrderMessage) * count);
    infile.close();

    std::printf("  Orders loaded: %lu\n\n", count);

    // Run 1: reference (collect trades)
    std::printf("  Run 1 (reference)...\n");
    auto reference = run_replay(orders, true);
    std::printf("    Trades: %lu | Volume: %lu | Time: %.3fs | %.0f orders/sec\n",
               reference.trades_count, reference.total_volume, reference.elapsed_s,
               count / reference.elapsed_s);

    if (verbose && !reference.trades.empty()) {
        std::printf("    First 5 trades:\n");
        for (std::size_t i = 0; i < std::min<std::size_t>(5, reference.trades.size()); ++i) {
            const auto& t = reference.trades[i];
            std::printf("      #%zu: agg=%lu pas=%lu price=$%.2f qty=%u side=%c\n",
                       i, t.aggressive_order_id, t.passive_order_id,
                       hft::price_to_double(t.price), t.quantity,
                       static_cast<char>(t.aggressive_side));
        }
    }

    // Runs 2-N: verify against reference
    bool all_deterministic = true;
    double total_time = reference.elapsed_s;

    for (int run = 2; run <= num_runs; ++run) {
        auto result = run_replay(orders, true);
        total_time += result.elapsed_s;

        bool match = true;
        if (result.trades_count != reference.trades_count) {
            match = false;
            std::printf("  Run %d: FAIL — trade count %lu != %lu\n",
                       run, result.trades_count, reference.trades_count);
        } else {
            // Bit-compare every trade
            for (std::size_t i = 0; i < reference.trades.size(); ++i) {
                if (std::memcmp(&result.trades[i], &reference.trades[i],
                               sizeof(hft::TradeMessage)) != 0) {
                    match = false;
                    std::printf("  Run %d: FAIL — trade #%zu differs\n", run, i);
                    break;
                }
            }
        }

        if (match) {
            std::printf("  Run %d: PASS (%.3fs)\n", run, result.elapsed_s);
        } else {
            all_deterministic = false;
        }
    }

    // Summary
    std::printf("\n  ════════════════════════════════════════════\n");
    std::printf("  DETERMINISM: %s\n", all_deterministic ? "VERIFIED ✓" : "FAILED ✗");
    std::printf("  Runs: %d | All bit-identical: %s\n",
               num_runs, all_deterministic ? "YES" : "NO");
    std::printf("  Avg throughput: %.0f orders/sec\n", count * num_runs / total_time);
    std::printf("  ════════════════════════════════════════════\n");

    return all_deterministic ? 0 : 1;
}
