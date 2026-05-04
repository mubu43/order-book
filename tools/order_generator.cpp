#include "matching_engine.h"
#include <chrono>
#include <cstdio>
#include <cstring>
#include <cstdlib>
#include <random>
#include <fstream>
#include <vector>

/// Order generator: creates realistic order flow for testing the matching engine.
/// Supports saving to binary file for deterministic replay (see replay_test tool).

struct GeneratorConfig {
    uint64_t num_orders = 1'000'000;
    double base_price = 100.00;      // Center price
    double price_range = 2.00;       // ±$2 from center
    double tick_size = 0.01;         // $0.01 minimum increment
    double cancel_rate = 0.15;       // 15% of orders are cancels
    double modify_rate = 0.05;       // 5% are modifies
    uint32_t min_qty = 100;
    uint32_t max_qty = 5000;
    uint64_t seed = 42;
    const char* output_file = nullptr; // If set, write orders to file
    bool run_engine = true;           // Process through engine
};

/// Generate orders and optionally save to file for replay.
void generate_orders(const GeneratorConfig& cfg) {
    std::mt19937_64 rng(cfg.seed);

    hft::MatchingEngine engine;
    uint64_t trade_count = 0;
    uint64_t volume = 0;

    engine.set_trade_callback([&](const hft::TradeMessage& trade) {
        trade_count++;
        volume += trade.quantity;
    });

    // File output (binary)
    std::ofstream outfile;
    if (cfg.output_file) {
        outfile.open(cfg.output_file, std::ios::binary);
        if (!outfile) {
            std::fprintf(stderr, "Error: cannot open %s for writing\n", cfg.output_file);
            return;
        }
        // Write header
        uint64_t count = cfg.num_orders;
        outfile.write(reinterpret_cast<const char*>(&count), sizeof(count));
    }

    int ticks_in_range = static_cast<int>(cfg.price_range * 2 / cfg.tick_size);
    std::vector<uint64_t> active_order_ids;

    auto start = std::chrono::steady_clock::now();

    for (uint64_t i = 0; i < cfg.num_orders; ++i) {
        hft::OrderMessage msg{};
        msg.timestamp = i; // Sequential for determinism

        double roll = static_cast<double>(rng() % 10000) / 10000.0;

        if (roll < cfg.cancel_rate && !active_order_ids.empty()) {
            // Cancel an existing order
            msg.action = hft::ActionType::CANCEL;
            std::size_t idx = rng() % active_order_ids.size();
            msg.order_id = active_order_ids[idx];
            // Remove from active list (swap with last)
            active_order_ids[idx] = active_order_ids.back();
            active_order_ids.pop_back();
        } else if (roll < cfg.cancel_rate + cfg.modify_rate && !active_order_ids.empty()) {
            // Modify an existing order
            msg.action = hft::ActionType::MODIFY;
            std::size_t idx = rng() % active_order_ids.size();
            msg.order_id = active_order_ids[idx];
            msg.side = (rng() % 2 == 0) ? hft::Side::BUY : hft::Side::SELL;
            int tick_offset = rng() % ticks_in_range;
            msg.price = hft::double_to_price(cfg.base_price - cfg.price_range + tick_offset * cfg.tick_size);
            msg.quantity = cfg.min_qty + rng() % (cfg.max_qty - cfg.min_qty);
            std::memcpy(msg.symbol, "TEST", 5);
        } else {
            // Add new order
            msg.action = hft::ActionType::ADD;
            msg.order_id = i + 1;
            msg.side = (rng() % 2 == 0) ? hft::Side::BUY : hft::Side::SELL;
            int tick_offset = rng() % ticks_in_range;
            msg.price = hft::double_to_price(cfg.base_price - cfg.price_range + tick_offset * cfg.tick_size);
            msg.quantity = cfg.min_qty + rng() % (cfg.max_qty - cfg.min_qty);
            std::memcpy(msg.symbol, "TEST", 5);
            active_order_ids.push_back(msg.order_id);
        }

        // Write to file
        if (cfg.output_file) {
            outfile.write(reinterpret_cast<const char*>(&msg), sizeof(msg));
        }

        // Process through engine
        if (cfg.run_engine) {
            engine.process_order(msg);
        }
    }

    auto end = std::chrono::steady_clock::now();
    double elapsed_s = std::chrono::duration<double>(end - start).count();

    if (cfg.output_file) {
        outfile.close();
        std::printf("  Written %lu orders to %s (%zu bytes)\n",
                   cfg.num_orders, cfg.output_file,
                   sizeof(uint64_t) + sizeof(hft::OrderMessage) * cfg.num_orders);
    }

    if (cfg.run_engine) {
        std::printf("  Orders processed: %lu\n", cfg.num_orders);
        std::printf("  Trades: %lu\n", trade_count);
        std::printf("  Volume: %lu\n", volume);
        std::printf("  Elapsed: %.3f sec\n", elapsed_s);
        std::printf("  Throughput: %.0f orders/sec\n", cfg.num_orders / elapsed_s);
        std::printf("  Orders in book: %u\n", engine.book().order_count());
        std::printf("  Best bid: $%.2f  Best ask: $%.2f\n",
                   hft::price_to_double(engine.book().best_bid()),
                   hft::price_to_double(engine.book().best_ask()));
    }
}

void print_usage(const char* argv0) {
    std::printf("Usage: %s [options]\n", argv0);
    std::printf("  -n <count>     Number of orders (default: 1000000)\n");
    std::printf("  -p <price>     Base price (default: 100.00)\n");
    std::printf("  -r <range>     Price range ± (default: 2.00)\n");
    std::printf("  -s <seed>      Random seed (default: 42)\n");
    std::printf("  -o <file>      Output file (binary, for replay)\n");
    std::printf("  --no-engine    Don't process through engine (just generate)\n");
    std::printf("  -h             Show help\n");
    std::printf("\nExample:\n");
    std::printf("  %s -n 5000000 -o orders.bin\n", argv0);
    std::printf("  %s -n 10000000 -s 123\n", argv0);
}

int main(int argc, char* argv[]) {
    GeneratorConfig cfg;

    for (int i = 1; i < argc; ++i) {
        if (std::strcmp(argv[i], "-n") == 0 && i + 1 < argc) {
            cfg.num_orders = std::stoull(argv[++i]);
        } else if (std::strcmp(argv[i], "-p") == 0 && i + 1 < argc) {
            cfg.base_price = std::atof(argv[++i]);
        } else if (std::strcmp(argv[i], "-r") == 0 && i + 1 < argc) {
            cfg.price_range = std::atof(argv[++i]);
        } else if (std::strcmp(argv[i], "-s") == 0 && i + 1 < argc) {
            cfg.seed = std::stoull(argv[++i]);
        } else if (std::strcmp(argv[i], "-o") == 0 && i + 1 < argc) {
            cfg.output_file = argv[++i];
        } else if (std::strcmp(argv[i], "--no-engine") == 0) {
            cfg.run_engine = false;
        } else if (std::strcmp(argv[i], "-h") == 0 || std::strcmp(argv[i], "--help") == 0) {
            print_usage(argv[0]);
            return 0;
        }
    }

    std::printf("╔══════════════════════════════════════════════════════════╗\n");
    std::printf("║     Order Generator — Realistic Market Simulation       ║\n");
    std::printf("╚══════════════════════════════════════════════════════════╝\n");
    std::printf("  Orders: %lu\n", cfg.num_orders);
    std::printf("  Price: $%.2f ± $%.2f\n", cfg.base_price, cfg.price_range);
    std::printf("  Cancel rate: %.0f%%  Modify rate: %.0f%%\n",
               cfg.cancel_rate * 100, cfg.modify_rate * 100);
    std::printf("  Seed: %lu\n", cfg.seed);
    std::printf("\n");

    generate_orders(cfg);

    return 0;
}
