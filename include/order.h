#pragma once

#include <cstdint>
#include <cstring>

namespace hft {

// ============================================================================
// Order and trade types for the matching engine.
// All types are trivially copyable for SPSC queue compatibility.
// Fixed-point prices: price * 10000 (4 decimal places).
// ============================================================================

/// Price type: fixed-point integer (real_price * 10000)
/// e.g., $150.25 = 1502500
using Price = int64_t;

/// Order ID: unique across all orders
using OrderId = uint64_t;

/// Quantity type
using Qty = uint32_t;

/// Side of the order book
enum class Side : uint8_t {
    BUY  = 'B',
    SELL = 'S',
};

/// Type of action to perform
enum class ActionType : uint8_t {
    ADD    = 'A',   // Add a new order
    CANCEL = 'C',   // Cancel an existing order
    MODIFY = 'M',   // Modify price/qty of existing order
};

/// Input order message (fed into the matching engine via SPSC queue)
struct OrderMessage {
    ActionType action;
    Side       side;
    uint8_t    pad[2];
    OrderId    order_id;
    Price      price;       // For ADD/MODIFY
    Qty        quantity;    // For ADD/MODIFY (or partial cancel qty)
    char       symbol[8];  // Instrument identifier
    uint64_t   timestamp;  // Nanosecond timestamp (for latency measurement)
};
static_assert(sizeof(OrderMessage) == 40);

/// Output trade message (produced by matching engine, sent via SPSC queue)
struct TradeMessage {
    OrderId    aggressive_order_id;  // Taker
    OrderId    passive_order_id;     // Maker (resting order)
    Price      price;                // Execution price
    Qty        quantity;             // Executed quantity
    Side       aggressive_side;      // Side of the aggressor
    uint8_t    pad[3];
    char       symbol[8];
    uint64_t   timestamp;            // Match timestamp
};
static_assert(sizeof(TradeMessage) == 48);

/// Order stored in the book (intrusive linked list node)
struct Order {
    OrderId  order_id;
    Price    price;
    Qty      quantity;       // Remaining quantity
    Qty      original_qty;  // Original quantity (for reporting)
    Side     side;
    uint8_t  pad[3];
    uint64_t timestamp;     // Arrival time (for time priority)

    // Intrusive doubly-linked list pointers (within a price level)
    Order*   prev;
    Order*   next;

    // Link to price level (for O(1) cancel)
    void*    price_level;   // PriceLevel* (forward declared)
};

/// Price level: a doubly-linked list of orders at the same price
struct PriceLevel {
    Price    price;
    Qty      total_qty;     // Sum of all order quantities at this level
    uint32_t order_count;   // Number of orders at this level

    // Intrusive doubly-linked list of orders (FIFO: head=oldest, tail=newest)
    Order*   head;          // First order (highest time priority)
    Order*   tail;          // Last order

    // Linked list for iterating price levels in sorted order
    PriceLevel* prev_level;  // Better price (closer to spread)
    PriceLevel* next_level;  // Worse price (further from spread)

    bool empty() const { return head == nullptr; }

    /// Add order to tail (newest = lowest time priority)
    void push_back(Order* order) {
        order->prev = tail;
        order->next = nullptr;
        order->price_level = this;
        if (tail) {
            tail->next = order;
        } else {
            head = order;
        }
        tail = order;
        total_qty += order->quantity;
        order_count++;
    }

    /// Remove order from this level (O(1) with intrusive pointers)
    void remove(Order* order) {
        if (order->prev) {
            order->prev->next = order->next;
        } else {
            head = order->next;
        }
        if (order->next) {
            order->next->prev = order->prev;
        } else {
            tail = order->prev;
        }
        total_qty -= order->quantity;
        order_count--;
        order->prev = nullptr;
        order->next = nullptr;
        order->price_level = nullptr;
    }
};

// ============================================================================
// Constants
// ============================================================================

/// Maximum price levels in the pre-allocated array.
/// Covers prices from 0.0001 to MAX_PRICE_LEVELS * 0.0001.
/// For a $0-$1000 range at 0.01 tick: 100,000 levels.
static constexpr uint32_t MAX_PRICE_LEVELS = 200'000;

/// Maximum orders simultaneously in the book.
static constexpr uint32_t MAX_ORDERS = 1'000'000;

/// Price tick size (minimum price increment) in fixed-point.
/// 100 = $0.01 tick. Adjust for your instrument.
static constexpr Price TICK_SIZE = 100;

/// Null price sentinel
static constexpr Price NULL_PRICE = 0;

// ============================================================================
// Utility
// ============================================================================

/// Convert fixed-point price to array index.
/// index = price / TICK_SIZE
inline uint32_t price_to_index(Price price) {
    return static_cast<uint32_t>(price / TICK_SIZE);
}

/// Convert array index to price.
inline Price index_to_price(uint32_t index) {
    return static_cast<Price>(index) * TICK_SIZE;
}

/// Convert price to human-readable double.
inline double price_to_double(Price price) {
    return static_cast<double>(price) / 10000.0;
}

/// Convert human-readable double to fixed-point price.
inline Price double_to_price(double price) {
    return static_cast<Price>(price * 10000.0 + 0.5);
}

} // namespace hft
