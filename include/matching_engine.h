#pragma once

#include "order.h"
#include "order_book.h"
#include <cstdint>
#include <cstdio>
#include <vector>
#include <functional>

namespace hft {

/// Statistics for the matching engine.
struct EngineStats {
    uint64_t orders_processed = 0;
    uint64_t orders_added = 0;
    uint64_t orders_cancelled = 0;
    uint64_t orders_modified = 0;
    uint64_t trades_executed = 0;
    uint64_t total_volume = 0;        // Sum of all trade quantities
    uint64_t total_latency_ns = 0;    // Sum of processing times
    uint64_t min_latency_ns = UINT64_MAX;
    uint64_t max_latency_ns = 0;

    void reset() {
        orders_processed = 0;
        orders_added = 0;
        orders_cancelled = 0;
        orders_modified = 0;
        trades_executed = 0;
        total_volume = 0;
        total_latency_ns = 0;
        min_latency_ns = UINT64_MAX;
        max_latency_ns = 0;
    }
};

/// Callback for trade notifications.
using TradeCallback = std::function<void(const TradeMessage&)>;

/// The Matching Engine: processes order messages and executes trades.
///
/// Design:
///   - Single-threaded (no locks on the order book)
///   - Deterministic: same input → same output (always)
///   - Zero allocations during matching (all memory pre-allocated)
///   - Price-Time priority: best price first, then earliest arrival
///
/// Integration pattern (with Projects 1-3):
///   - Orders arrive via SPSC queue (Project 2) from network thread
///   - Order objects stored in pre-allocated pool (Project 1 concept)
///   - Trade outputs pushed to output SPSC queue for network send
class MatchingEngine {
public:
    explicit MatchingEngine(TradeCallback on_trade = nullptr)
        : trade_callback_(std::move(on_trade)) {}

    /// Process a single order message. Returns number of trades generated.
    uint32_t process_order(const OrderMessage& msg) noexcept {
        stats_.orders_processed++;

        switch (msg.action) {
            case ActionType::ADD:
                return handle_add(msg);
            case ActionType::CANCEL:
                handle_cancel(msg);
                return 0;
            case ActionType::MODIFY:
                return handle_modify(msg);
            default:
                return 0;
        }
    }

    /// Access the order book (read-only).
    [[nodiscard]] const OrderBook& book() const noexcept { return book_; }

    /// Access the order book (mutable, for snapshotting).
    [[nodiscard]] OrderBook& book() noexcept { return book_; }

    /// Get engine statistics.
    [[nodiscard]] const EngineStats& stats() const noexcept { return stats_; }

    /// Reset statistics.
    void reset_stats() noexcept { stats_.reset(); }

    /// Set trade callback.
    void set_trade_callback(TradeCallback cb) { trade_callback_ = std::move(cb); }

    /// Get all trades from last batch (alternative to callback).
    [[nodiscard]] const std::vector<TradeMessage>& recent_trades() const noexcept {
        return recent_trades_;
    }

    /// Clear recent trades buffer.
    void clear_recent_trades() noexcept { recent_trades_.clear(); }

private:
    OrderBook book_;
    EngineStats stats_;
    TradeCallback trade_callback_;
    std::vector<TradeMessage> recent_trades_;

    /// Handle ADD order: try to match, then rest remainder in book.
    uint32_t handle_add(const OrderMessage& msg) noexcept {
        stats_.orders_added++;

        // Allocate order from pool
        Order* order = book_.order_pool().allocate();
        if (__builtin_expect(order == nullptr, 0)) {
            return 0; // Pool exhausted
        }

        order->order_id = msg.order_id;
        order->price = msg.price;
        order->quantity = msg.quantity;
        order->original_qty = msg.quantity;
        order->side = msg.side;
        order->timestamp = msg.timestamp;

        // Try to match against opposite side
        uint32_t trades = try_match(order, msg);

        // If order still has remaining quantity, add to book
        if (order->quantity > 0) {
            book_.order_map().insert(order->order_id, order);
            if (order->side == Side::BUY) {
                book_.bids().add_order(order);
            } else {
                book_.asks().add_order(order);
            }
        } else {
            // Fully filled — return to pool
            book_.order_pool().deallocate(order);
        }

        return trades;
    }

    /// Handle CANCEL order: remove from book.
    void handle_cancel(const OrderMessage& msg) noexcept {
        Order* order = book_.order_map().find(msg.order_id);
        if (__builtin_expect(order == nullptr, 0)) {
            return; // Order not found (already filled or cancelled)
        }

        // Remove from book side
        if (order->side == Side::BUY) {
            book_.bids().remove_order(order);
        } else {
            book_.asks().remove_order(order);
        }

        // Remove from map and return to pool
        book_.order_map().erase(order->order_id);
        book_.order_pool().deallocate(order);
        stats_.orders_cancelled++;
    }

    /// Handle MODIFY order: cancel + re-add (loses time priority).
    uint32_t handle_modify(const OrderMessage& msg) noexcept {
        // Cancel existing
        Order* existing = book_.order_map().find(msg.order_id);
        if (!existing) return 0;

        // Remove from book
        if (existing->side == Side::BUY) {
            book_.bids().remove_order(existing);
        } else {
            book_.asks().remove_order(existing);
        }
        book_.order_map().erase(existing->order_id);
        book_.order_pool().deallocate(existing);

        stats_.orders_modified++;

        // Re-add with new price/qty (as new ADD)
        return handle_add(msg);
    }

    /// Try to match an aggressive order against the opposite book side.
    /// Returns number of trades generated.
    uint32_t try_match(Order* aggressor, const OrderMessage& original_msg) noexcept {
        uint32_t trade_count = 0;

        BookSide& opposite = (aggressor->side == Side::BUY)
                              ? book_.asks() : book_.bids();

        while (aggressor->quantity > 0 && !opposite.empty()) {
            PriceLevel* best = opposite.best();

            // Check if prices cross
            if (aggressor->side == Side::BUY) {
                if (aggressor->price < best->price) break; // No match
            } else {
                if (aggressor->price > best->price) break; // No match
            }

            // Match against orders at this price level (FIFO)
            Order* passive = best->head;
            while (passive && aggressor->quantity > 0) {
                Order* next_passive = passive->next; // Save before potential removal

                // Determine fill quantity
                Qty fill_qty = (aggressor->quantity < passive->quantity)
                               ? aggressor->quantity : passive->quantity;

                // Execute trade
                emit_trade(aggressor, passive, best->price, fill_qty, original_msg);
                trade_count++;

                // Update quantities
                aggressor->quantity -= fill_qty;
                opposite.reduce_order(passive, fill_qty);

                // If passive is fully filled, remove from map and pool
                if (passive->quantity == 0) {
                    book_.order_map().erase(passive->order_id);
                    book_.order_pool().deallocate(passive);
                }

                passive = next_passive;
            }
        }

        return trade_count;
    }

    /// Emit a trade message.
    void emit_trade(const Order* aggressor, const Order* passive,
                    Price price, Qty quantity, const OrderMessage& original_msg) noexcept {
        TradeMessage trade{};
        trade.aggressive_order_id = aggressor->order_id;
        trade.passive_order_id = passive->order_id;
        trade.price = price;
        trade.quantity = quantity;
        trade.aggressive_side = aggressor->side;
        std::memcpy(trade.symbol, original_msg.symbol, 8);
        trade.timestamp = original_msg.timestamp;

        stats_.trades_executed++;
        stats_.total_volume += quantity;

        // Store for batch retrieval
        recent_trades_.push_back(trade);

        // Notify via callback
        if (trade_callback_) {
            trade_callback_(trade);
        }
    }
};

} // namespace hft
