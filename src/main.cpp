#include "matching_engine.h"
#include <chrono>
#include <cstdio>
#include <cstring>
#include <cstdlib>
#include <vector>
#include <random>
#include <algorithm>
#include <numeric>

// ============================================================================
// Utility
// ============================================================================

static inline uint64_t now_ns() {
    auto tp = std::chrono::steady_clock::now();
    return std::chrono::duration_cast<std::chrono::nanoseconds>(
        tp.time_since_epoch()).count();
}

// ============================================================================
// Test 1: Basic matching correctness
// ============================================================================

void test_basic_matching() {
    std::printf("\n=== Test: Basic Matching Correctness ===\n");

    hft::MatchingEngine engine;

    // Add sell order at $100.00
    hft::OrderMessage sell{};
    sell.action = hft::ActionType::ADD;
    sell.side = hft::Side::SELL;
    sell.order_id = 1;
    sell.price = hft::double_to_price(100.00);
    sell.quantity = 500;
    std::memcpy(sell.symbol, "AAPL", 5);
    sell.timestamp = now_ns();

    engine.process_order(sell);
    std::printf("  Added SELL 500@100.00 (id=1)\n");

    // Add buy order at $100.00 → should match
    hft::OrderMessage buy{};
    buy.action = hft::ActionType::ADD;
    buy.side = hft::Side::BUY;
    buy.order_id = 2;
    buy.price = hft::double_to_price(100.00);
    buy.quantity = 300;
    std::memcpy(buy.symbol, "AAPL", 5);
    buy.timestamp = now_ns();

    uint32_t trades = engine.process_order(buy);
    std::printf("  Added BUY 300@100.00 (id=2) → %u trade(s)\n", trades);

    // Verify
    bool pass = true;
    if (trades != 1) { pass = false; std::printf("  FAIL: expected 1 trade\n"); }

    const auto& recent = engine.recent_trades();
    if (!recent.empty()) {
        const auto& t = recent[0];
        if (t.quantity != 300) { pass = false; std::printf("  FAIL: trade qty=%u\n", t.quantity); }
        if (t.price != hft::double_to_price(100.00)) { pass = false; std::printf("  FAIL: trade price\n"); }
        if (t.aggressive_order_id != 2) { pass = false; std::printf("  FAIL: aggressor\n"); }
        if (t.passive_order_id != 1) { pass = false; std::printf("  FAIL: passive\n"); }
    } else {
        pass = false;
        std::printf("  FAIL: no trades recorded\n");
    }

    // Remaining sell order should have 200 qty
    if (engine.book().best_ask() != hft::double_to_price(100.00)) {
        pass = false;
        std::printf("  FAIL: best ask should still be 100.00\n");
    }

    std::printf("  Result: %s\n", pass ? "PASS" : "FAIL");
}

// ============================================================================
// Test 2: Price-time priority
// ============================================================================

void test_price_time_priority() {
    std::printf("\n=== Test: Price-Time Priority ===\n");

    hft::MatchingEngine engine;

    // Add 3 sell orders at different prices
    for (int i = 0; i < 3; ++i) {
        hft::OrderMessage sell{};
        sell.action = hft::ActionType::ADD;
        sell.side = hft::Side::SELL;
        sell.order_id = i + 1;
        sell.price = hft::double_to_price(100.00 + i * 0.01); // 100.00, 100.01, 100.02
        sell.quantity = 100;
        std::memcpy(sell.symbol, "AAPL", 5);
        sell.timestamp = now_ns() + i;
        engine.process_order(sell);
    }

    // Add 2 sell orders at same price (test time priority)
    hft::OrderMessage sell_early{};
    sell_early.action = hft::ActionType::ADD;
    sell_early.side = hft::Side::SELL;
    sell_early.order_id = 10;
    sell_early.price = hft::double_to_price(99.99);
    sell_early.quantity = 50;
    std::memcpy(sell_early.symbol, "AAPL", 5);
    sell_early.timestamp = now_ns();
    engine.process_order(sell_early);

    hft::OrderMessage sell_late{};
    sell_late.action = hft::ActionType::ADD;
    sell_late.side = hft::Side::SELL;
    sell_late.order_id = 11;
    sell_late.price = hft::double_to_price(99.99);
    sell_late.quantity = 50;
    std::memcpy(sell_late.symbol, "AAPL", 5);
    sell_late.timestamp = now_ns() + 1000;
    engine.process_order(sell_late);

    // Aggressive buy should match best price first, then FIFO within price
    hft::OrderMessage buy{};
    buy.action = hft::ActionType::ADD;
    buy.side = hft::Side::BUY;
    buy.order_id = 100;
    buy.price = hft::double_to_price(100.02); // Willing to pay up to 100.02
    buy.quantity = 150;
    std::memcpy(buy.symbol, "AAPL", 5);
    buy.timestamp = now_ns();

    engine.process_order(buy);

    bool pass = true;
    const auto& trades = engine.recent_trades();

    // Should get: 50@99.99 (id=10), 50@99.99 (id=11), 50@100.00 (id=1)
    if (trades.size() != 3) {
        pass = false;
        std::printf("  FAIL: expected 3 trades, got %zu\n", trades.size());
    } else {
        if (trades[0].passive_order_id != 10 || trades[0].price != hft::double_to_price(99.99)) {
            pass = false;
            std::printf("  FAIL: first match should be id=10 @ 99.99\n");
        }
        if (trades[1].passive_order_id != 11 || trades[1].price != hft::double_to_price(99.99)) {
            pass = false;
            std::printf("  FAIL: second match should be id=11 @ 99.99 (time priority)\n");
        }
        if (trades[2].passive_order_id != 1 || trades[2].price != hft::double_to_price(100.00)) {
            pass = false;
            std::printf("  FAIL: third match should be id=1 @ 100.00\n");
        }
    }

    std::printf("  Result: %s\n", pass ? "PASS" : "FAIL");
}

// ============================================================================
// Test 3: Cancel order
// ============================================================================

void test_cancel() {
    std::printf("\n=== Test: Order Cancellation ===\n");

    hft::MatchingEngine engine;

    // Add order
    hft::OrderMessage add{};
    add.action = hft::ActionType::ADD;
    add.side = hft::Side::BUY;
    add.order_id = 42;
    add.price = hft::double_to_price(99.50);
    add.quantity = 1000;
    std::memcpy(add.symbol, "AAPL", 5);
    add.timestamp = now_ns();
    engine.process_order(add);

    // Cancel it
    hft::OrderMessage cancel{};
    cancel.action = hft::ActionType::CANCEL;
    cancel.order_id = 42;
    cancel.timestamp = now_ns();
    engine.process_order(cancel);

    bool pass = engine.book().bids().empty();
    std::printf("  Cancel order 42: book empty = %s → %s\n",
               pass ? "true" : "false", pass ? "PASS" : "FAIL");
}

// ============================================================================
// Test 4: Throughput benchmark
// ============================================================================

void bench_throughput(std::size_t num_orders) {
    std::printf("\n=== Benchmark: Throughput (%zu orders) ===\n", num_orders);

    hft::MatchingEngine engine;
    std::mt19937_64 rng(12345);

    // Pre-generate all orders for determinism
    std::vector<hft::OrderMessage> orders(num_orders);
    for (std::size_t i = 0; i < num_orders; ++i) {
        orders[i].action = hft::ActionType::ADD;
        orders[i].side = (rng() % 2 == 0) ? hft::Side::BUY : hft::Side::SELL;
        orders[i].order_id = i + 1;
        // Price around $100 with ±$2 range, $0.01 ticks
        orders[i].price = hft::double_to_price(98.00 + (rng() % 400) * 0.01);
        orders[i].quantity = 100 + rng() % 900;
        std::memcpy(orders[i].symbol, "AAPL", 5);
        orders[i].timestamp = 0; // Not used for timing
    }

    // Warm up
    for (int i = 0; i < 1000; ++i) {
        engine.process_order(orders[i]);
    }
    engine.clear_recent_trades();
    engine.reset_stats();

    // Benchmark
    auto start = std::chrono::steady_clock::now();

    for (std::size_t i = 1000; i < num_orders; ++i) {
        engine.process_order(orders[i]);
    }

    auto end = std::chrono::steady_clock::now();
    double elapsed_s = std::chrono::duration<double>(end - start).count();
    double ops = (num_orders - 1000) / elapsed_s;

    std::printf("  Elapsed: %.3f seconds\n", elapsed_s);
    std::printf("  Throughput: %.2f K orders/sec\n", ops / 1000.0);
    std::printf("  Per order: %.1f ns\n", elapsed_s * 1e9 / (num_orders - 1000));
    std::printf("  Trades generated: %lu\n", engine.stats().trades_executed);
    std::printf("  Total volume: %lu\n", engine.stats().total_volume);
    std::printf("  Orders in book: %u\n", engine.book().order_count());
}

// ============================================================================
// Test 5: Latency benchmark
// ============================================================================

void bench_latency(std::size_t num_orders) {
    std::printf("\n=== Benchmark: Per-Order Latency (%zu orders) ===\n", num_orders);

    hft::MatchingEngine engine;
    std::mt19937_64 rng(54321);
    std::vector<uint64_t> latencies;
    latencies.reserve(num_orders);

    // Pre-seed book with some orders
    for (int i = 0; i < 5000; ++i) {
        hft::OrderMessage seed{};
        seed.action = hft::ActionType::ADD;
        seed.side = (i % 2 == 0) ? hft::Side::BUY : hft::Side::SELL;
        seed.order_id = i + 1;
        seed.price = (seed.side == hft::Side::BUY)
                     ? hft::double_to_price(99.00 + (rng() % 100) * 0.01)
                     : hft::double_to_price(100.00 + (rng() % 100) * 0.01);
        seed.quantity = 100 + rng() % 900;
        std::memcpy(seed.symbol, "AAPL", 5);
        seed.timestamp = now_ns();
        engine.process_order(seed);
    }
    engine.clear_recent_trades();

    // Measure latency for each order
    for (std::size_t i = 0; i < num_orders; ++i) {
        hft::OrderMessage msg{};
        msg.action = hft::ActionType::ADD;
        msg.side = (rng() % 2 == 0) ? hft::Side::BUY : hft::Side::SELL;
        msg.order_id = 100000 + i;
        msg.price = (msg.side == hft::Side::BUY)
                    ? hft::double_to_price(99.00 + (rng() % 200) * 0.01)
                    : hft::double_to_price(99.00 + (rng() % 200) * 0.01);
        msg.quantity = 100 + rng() % 900;
        std::memcpy(msg.symbol, "AAPL", 5);

        uint64_t t0 = now_ns();
        engine.process_order(msg);
        uint64_t t1 = now_ns();

        latencies.push_back(t1 - t0);
    }

    // Statistics
    std::sort(latencies.begin(), latencies.end());
    uint64_t sum = std::accumulate(latencies.begin(), latencies.end(), 0ULL);
    double avg = static_cast<double>(sum) / num_orders;

    std::printf("  Latency (ns):\n");
    std::printf("    Min:    %lu\n", latencies[0]);
    std::printf("    P50:    %lu\n", latencies[num_orders / 2]);
    std::printf("    P90:    %lu\n", latencies[num_orders * 90 / 100]);
    std::printf("    P99:    %lu\n", latencies[num_orders * 99 / 100]);
    std::printf("    P99.9:  %lu\n", latencies[num_orders * 999 / 1000]);
    std::printf("    Max:    %lu\n", latencies[num_orders - 1]);
    std::printf("    Avg:    %.1f\n", avg);
    std::printf("  Target: P99 < 10,000ns (10μs): %s\n",
               latencies[num_orders * 99 / 100] < 10000 ? "PASS" : "FAIL");
}

// ============================================================================
// Test 6: Determinism verification
// ============================================================================

void test_determinism(std::size_t num_orders, int num_runs) {
    std::printf("\n=== Test: Determinism (%d runs x %zu orders) ===\n",
               num_runs, num_orders);

    // Generate fixed order sequence
    std::vector<hft::OrderMessage> orders(num_orders);
    std::mt19937_64 rng(99999);
    for (std::size_t i = 0; i < num_orders; ++i) {
        orders[i].action = hft::ActionType::ADD;
        orders[i].side = (rng() % 2 == 0) ? hft::Side::BUY : hft::Side::SELL;
        orders[i].order_id = i + 1;
        orders[i].price = hft::double_to_price(99.00 + (rng() % 200) * 0.01);
        orders[i].quantity = 100 + rng() % 500;
        std::memcpy(orders[i].symbol, "TEST", 5);
        orders[i].timestamp = i; // Deterministic timestamps
    }

    // Sprinkle in some cancels
    for (std::size_t i = num_orders / 2; i < num_orders; ++i) {
        if (rng() % 5 == 0) {
            orders[i].action = hft::ActionType::CANCEL;
            orders[i].order_id = rng() % (i / 2) + 1; // Cancel earlier order
        }
    }

    // Run multiple times, collect trade outputs
    std::vector<std::vector<hft::TradeMessage>> all_runs;

    for (int run = 0; run < num_runs; ++run) {
        hft::MatchingEngine engine;
        for (std::size_t i = 0; i < num_orders; ++i) {
            engine.process_order(orders[i]);
        }
        all_runs.push_back(engine.recent_trades());
    }

    // Compare all runs against the first
    bool deterministic = true;
    for (int run = 1; run < num_runs; ++run) {
        if (all_runs[run].size() != all_runs[0].size()) {
            deterministic = false;
            std::printf("  Run %d: trade count %zu != %zu\n",
                       run, all_runs[run].size(), all_runs[0].size());
            break;
        }
        for (std::size_t i = 0; i < all_runs[0].size(); ++i) {
            if (std::memcmp(&all_runs[run][i], &all_runs[0][i], sizeof(hft::TradeMessage)) != 0) {
                deterministic = false;
                std::printf("  Run %d: trade %zu differs\n", run, i);
                break;
            }
        }
    }

    std::printf("  Trades per run: %zu\n", all_runs[0].size());
    std::printf("  Deterministic across %d runs: %s\n",
               num_runs, deterministic ? "PASS" : "FAIL");
}

// ============================================================================
// Test 7: Book display
// ============================================================================

void demo_book_display() {
    std::printf("\n=== Demo: Order Book Display ===\n");

    hft::MatchingEngine engine;

    // Build a realistic book
    struct { double price; uint32_t qty; hft::Side side; } seed_orders[] = {
        {100.05, 200, hft::Side::SELL},
        {100.04, 150, hft::Side::SELL},
        {100.03, 300, hft::Side::SELL},
        {100.02, 500, hft::Side::SELL},
        {100.01, 1000, hft::Side::SELL},
        {100.00, 800, hft::Side::BUY},
        {99.99,  1200, hft::Side::BUY},
        {99.98,  600, hft::Side::BUY},
        {99.97,  400, hft::Side::BUY},
        {99.96,  250, hft::Side::BUY},
    };

    for (int i = 0; i < 10; ++i) {
        hft::OrderMessage msg{};
        msg.action = hft::ActionType::ADD;
        msg.side = seed_orders[i].side;
        msg.order_id = i + 1;
        msg.price = hft::double_to_price(seed_orders[i].price);
        msg.quantity = seed_orders[i].qty;
        std::memcpy(msg.symbol, "AAPL", 5);
        msg.timestamp = now_ns();
        engine.process_order(msg);
    }

    // Display
    std::printf("\n  ┌─────────────────────────────────────────┐\n");
    std::printf("  │         AAPL Order Book                  │\n");
    std::printf("  ├──────────┬──────────┬───────────────────┤\n");
    std::printf("  │  BID QTY │  PRICE   │  ASK QTY          │\n");
    std::printf("  ├──────────┼──────────┼───────────────────┤\n");

    // Display asks (top, worst to best)
    std::vector<std::pair<double, uint32_t>> asks;
    auto* ask_level = engine.book().asks().best();
    while (ask_level) {
        asks.push_back({hft::price_to_double(ask_level->price), ask_level->total_qty});
        ask_level = ask_level->next_level;
    }
    for (int i = static_cast<int>(asks.size()) - 1; i >= 0; --i) {
        std::printf("  │          │ %7.2f  │  %-6u            │\n",
                   asks[i].first, asks[i].second);
    }

    std::printf("  ├──────────┼──────────┼───────────────────┤\n");
    std::printf("  │          │  SPREAD  │  $%.2f             │\n",
               hft::price_to_double(engine.book().spread()));
    std::printf("  ├──────────┼──────────┼───────────────────┤\n");

    // Display bids (best to worst)
    auto* bid_level = engine.book().bids().best();
    while (bid_level) {
        std::printf("  │  %-6u  │ %7.2f  │                   │\n",
                   bid_level->total_qty, hft::price_to_double(bid_level->price));
        bid_level = bid_level->next_level;
    }

    std::printf("  └──────────┴──────────┴───────────────────┘\n");
    std::printf("  Best Bid: $%.2f  Best Ask: $%.2f  Spread: $%.4f\n",
               hft::price_to_double(engine.book().best_bid()),
               hft::price_to_double(engine.book().best_ask()),
               hft::price_to_double(engine.book().spread()));
}

// ============================================================================
// Main
// ============================================================================

int main(int argc, char* argv[]) {
    std::printf("╔══════════════════════════════════════════════════════════╗\n");
    std::printf("║   Limit Order Book — Matching Engine Demo & Benchmark   ║\n");
    std::printf("╚══════════════════════════════════════════════════════════╝\n");

    // Correctness tests
    test_basic_matching();
    test_price_time_priority();
    test_cancel();

    // Visual demo
    demo_book_display();

    // Performance benchmarks
    bench_throughput(1'000'000);
    bench_latency(100'000);

    // Determinism
    test_determinism(50'000, 10);

    std::printf("\n══════════════════════════════════════════════════════════\n");
    std::printf("Key design choices:\n");
    std::printf("  • Pre-allocated order pool (Project 1 concept) → 0 mallocs\n");
    std::printf("  • Intrusive linked lists → O(1) insert/remove, no allocations\n");
    std::printf("  • Price-indexed array → O(1) price level lookup\n");
    std::printf("  • Single-threaded matching → no locks on the book\n");
    std::printf("  • Deterministic: same input → bit-identical output\n");

    return 0;
}
