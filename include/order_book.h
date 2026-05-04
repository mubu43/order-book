#pragma once

#include "order.h"
#include <cstdint>
#include <cstring>
#include <cassert>
#include <sys/mman.h>

namespace hft {

/// Arena-based order pool: pre-allocates all Order objects.
/// O(1) allocation and deallocation via free list.
/// Zero heap allocations during matching.
class OrderPool {
public:
    explicit OrderPool(uint32_t capacity = MAX_ORDERS) : capacity_(capacity) {
        // mmap a contiguous block for all Order objects
        std::size_t size = sizeof(Order) * capacity_;
        orders_ = static_cast<Order*>(::mmap(
            nullptr, size, PROT_READ | PROT_WRITE,
            MAP_PRIVATE | MAP_ANONYMOUS | MAP_POPULATE, -1, 0));
        assert(orders_ != MAP_FAILED);

        // Initialize free list
        free_list_ = static_cast<uint32_t*>(::mmap(
            nullptr, sizeof(uint32_t) * capacity_, PROT_READ | PROT_WRITE,
            MAP_PRIVATE | MAP_ANONYMOUS, -1, 0));
        assert(free_list_ != MAP_FAILED);

        for (uint32_t i = 0; i < capacity_; ++i) {
            free_list_[i] = capacity_ - 1 - i; // Stack: top has index 0
        }
        free_count_ = capacity_;
    }

    ~OrderPool() {
        if (orders_) {
            ::munmap(orders_, sizeof(Order) * capacity_);
        }
        if (free_list_) {
            ::munmap(free_list_, sizeof(uint32_t) * capacity_);
        }
    }

    OrderPool(const OrderPool&) = delete;
    OrderPool& operator=(const OrderPool&) = delete;

    /// Allocate an Order from the pool. Returns nullptr if exhausted.
    [[nodiscard]] Order* allocate() noexcept {
        if (__builtin_expect(free_count_ == 0, 0)) {
            return nullptr;
        }
        uint32_t idx = free_list_[--free_count_];
        Order* order = &orders_[idx];
        std::memset(order, 0, sizeof(Order));
        return order;
    }

    /// Return an Order to the pool.
    void deallocate(Order* order) noexcept {
        assert(order >= orders_ && order < orders_ + capacity_);
        uint32_t idx = static_cast<uint32_t>(order - orders_);
        free_list_[free_count_++] = idx;
    }

    [[nodiscard]] uint32_t used() const noexcept { return capacity_ - free_count_; }
    [[nodiscard]] uint32_t available() const noexcept { return free_count_; }

private:
    Order* orders_ = nullptr;
    uint32_t* free_list_ = nullptr;
    uint32_t capacity_;
    uint32_t free_count_ = 0;
};

/// Hash map for O(1) order lookup by OrderId.
/// Open-addressing with linear probing. Pre-allocated.
class OrderMap {
public:
    explicit OrderMap(uint32_t capacity = MAX_ORDERS * 2) : capacity_(capacity) {
        // Ensure power of 2 for bitwise modulo
        capacity_ = 1;
        while (capacity_ < capacity) capacity_ <<= 1;
        mask_ = capacity_ - 1;

        std::size_t size = sizeof(Entry) * capacity_;
        entries_ = static_cast<Entry*>(::mmap(
            nullptr, size, PROT_READ | PROT_WRITE,
            MAP_PRIVATE | MAP_ANONYMOUS | MAP_POPULATE, -1, 0));
        assert(entries_ != MAP_FAILED);

        // Mark all entries as empty
        for (uint32_t i = 0; i < capacity_; ++i) {
            entries_[i].key = EMPTY_KEY;
            entries_[i].value = nullptr;
        }
    }

    ~OrderMap() {
        if (entries_) {
            ::munmap(entries_, sizeof(Entry) * capacity_);
        }
    }

    OrderMap(const OrderMap&) = delete;
    OrderMap& operator=(const OrderMap&) = delete;

    /// Insert an order. Assumes no duplicate keys.
    void insert(OrderId id, Order* order) noexcept {
        uint32_t idx = hash(id) & mask_;
        while (entries_[idx].key != EMPTY_KEY) {
            idx = (idx + 1) & mask_;
        }
        entries_[idx].key = id;
        entries_[idx].value = order;
        size_++;
    }

    /// Find an order by ID. Returns nullptr if not found.
    [[nodiscard]] Order* find(OrderId id) const noexcept {
        uint32_t idx = hash(id) & mask_;
        while (entries_[idx].key != EMPTY_KEY) {
            if (entries_[idx].key == id) {
                return entries_[idx].value;
            }
            idx = (idx + 1) & mask_;
        }
        return nullptr;
    }

    /// Remove an order by ID.
    void erase(OrderId id) noexcept {
        uint32_t idx = hash(id) & mask_;
        while (entries_[idx].key != EMPTY_KEY) {
            if (entries_[idx].key == id) {
                // Tombstone deletion with re-insert of following cluster
                entries_[idx].key = EMPTY_KEY;
                entries_[idx].value = nullptr;
                size_--;
                // Rehash the cluster after the deleted entry
                idx = (idx + 1) & mask_;
                while (entries_[idx].key != EMPTY_KEY) {
                    OrderId rehash_key = entries_[idx].key;
                    Order* rehash_val = entries_[idx].value;
                    entries_[idx].key = EMPTY_KEY;
                    entries_[idx].value = nullptr;
                    size_--;
                    insert(rehash_key, rehash_val);
                    idx = (idx + 1) & mask_;
                }
                return;
            }
            idx = (idx + 1) & mask_;
        }
    }

    [[nodiscard]] uint32_t size() const noexcept { return size_; }

    /// Clear all entries.
    void clear() noexcept {
        for (uint32_t i = 0; i < capacity_; ++i) {
            entries_[i].key = EMPTY_KEY;
            entries_[i].value = nullptr;
        }
        size_ = 0;
    }

private:
    static constexpr OrderId EMPTY_KEY = UINT64_MAX;

    struct Entry {
        OrderId key;
        Order* value;
    };

    Entry* entries_ = nullptr;
    uint32_t capacity_;
    uint32_t mask_;
    uint32_t size_ = 0;

    /// Fast hash for uint64 keys (splitmix64-derived).
    static uint32_t hash(OrderId key) noexcept {
        key ^= key >> 33;
        key *= 0xff51afd7ed558ccdULL;
        key ^= key >> 33;
        key *= 0xc4ceb9fe1a85ec53ULL;
        key ^= key >> 33;
        return static_cast<uint32_t>(key);
    }
};

/// The Limit Order Book: one side (buy or sell).
/// Uses a pre-allocated array indexed by price level for O(1) price lookup.
/// Maintains a sorted linked list of active price levels for O(1) best price.
class BookSide {
public:
    explicit BookSide(Side side) : side_(side) {
        std::size_t size = sizeof(PriceLevel) * MAX_PRICE_LEVELS;
        levels_ = static_cast<PriceLevel*>(::mmap(
            nullptr, size, PROT_READ | PROT_WRITE,
            MAP_PRIVATE | MAP_ANONYMOUS | MAP_POPULATE, -1, 0));
        assert(levels_ != MAP_FAILED);

        // Initialize all levels
        for (uint32_t i = 0; i < MAX_PRICE_LEVELS; ++i) {
            levels_[i].price = index_to_price(i);
            levels_[i].total_qty = 0;
            levels_[i].order_count = 0;
            levels_[i].head = nullptr;
            levels_[i].tail = nullptr;
            levels_[i].prev_level = nullptr;
            levels_[i].next_level = nullptr;
        }
    }

    ~BookSide() {
        if (levels_) {
            ::munmap(levels_, sizeof(PriceLevel) * MAX_PRICE_LEVELS);
        }
    }

    BookSide(const BookSide&) = delete;
    BookSide& operator=(const BookSide&) = delete;

    /// Add an order to the book side.
    void add_order(Order* order) noexcept {
        uint32_t idx = price_to_index(order->price);
        assert(idx < MAX_PRICE_LEVELS);

        PriceLevel* level = &levels_[idx];
        bool was_empty = level->empty();

        level->push_back(order);

        // If this level was empty, insert it into the active level list
        if (was_empty) {
            insert_level(level);
        }
    }

    /// Remove an order from the book side.
    void remove_order(Order* order) noexcept {
        PriceLevel* level = static_cast<PriceLevel*>(order->price_level);
        if (!level) return;

        level->remove(order);

        // If level is now empty, remove from active list
        if (level->empty()) {
            remove_level(level);
        }
    }

    /// Reduce order quantity (partial fill).
    void reduce_order(Order* order, Qty filled_qty) noexcept {
        PriceLevel* level = static_cast<PriceLevel*>(order->price_level);
        order->quantity -= filled_qty;
        level->total_qty -= filled_qty;

        if (order->quantity == 0) {
            remove_order(order);
        }
    }

    /// Get the best price level (highest bid or lowest ask).
    [[nodiscard]] PriceLevel* best() const noexcept { return best_; }

    /// Get best price (0 if empty).
    [[nodiscard]] Price best_price() const noexcept {
        return best_ ? best_->price : NULL_PRICE;
    }

    /// Check if this side is empty.
    [[nodiscard]] bool empty() const noexcept { return best_ == nullptr; }

    /// Get total number of active price levels.
    [[nodiscard]] uint32_t level_count() const noexcept { return level_count_; }

    /// Get price level at a specific price.
    [[nodiscard]] PriceLevel* level_at(Price price) const noexcept {
        uint32_t idx = price_to_index(price);
        if (idx >= MAX_PRICE_LEVELS) return nullptr;
        return levels_[idx].empty() ? nullptr : &levels_[idx];
    }

private:
    Side side_;
    PriceLevel* levels_ = nullptr;  // Pre-allocated array indexed by price
    PriceLevel* best_ = nullptr;    // Best price level (head of active list)
    uint32_t level_count_ = 0;

    /// Insert a price level into the sorted active list.
    /// BUY side: sorted descending (best = highest price)
    /// SELL side: sorted ascending (best = lowest price)
    void insert_level(PriceLevel* level) noexcept {
        level_count_++;

        if (!best_) {
            best_ = level;
            level->prev_level = nullptr;
            level->next_level = nullptr;
            return;
        }

        // Find insertion point
        if (is_better_price(level->price, best_->price)) {
            // New best
            level->prev_level = nullptr;
            level->next_level = best_;
            best_->prev_level = level;
            best_ = level;
            return;
        }

        // Walk the list to find insertion point
        PriceLevel* curr = best_;
        while (curr->next_level && is_better_price(curr->next_level->price, level->price)) {
            curr = curr->next_level;
        }

        // Insert after curr
        level->prev_level = curr;
        level->next_level = curr->next_level;
        if (curr->next_level) {
            curr->next_level->prev_level = level;
        }
        curr->next_level = level;
    }

    /// Remove a price level from the active list.
    void remove_level(PriceLevel* level) noexcept {
        level_count_--;

        if (level->prev_level) {
            level->prev_level->next_level = level->next_level;
        } else {
            best_ = level->next_level;
        }
        if (level->next_level) {
            level->next_level->prev_level = level->prev_level;
        }
        level->prev_level = nullptr;
        level->next_level = nullptr;
    }

    /// Returns true if price_a is "better" than price_b for this side.
    bool is_better_price(Price price_a, Price price_b) const noexcept {
        if (side_ == Side::BUY) {
            return price_a > price_b;  // Higher bid is better
        } else {
            return price_a < price_b;  // Lower ask is better
        }
    }
};

/// Complete Order Book: both sides + order lookup.
class OrderBook {
public:
    OrderBook() : bids_(Side::BUY), asks_(Side::SELL) {}

    BookSide& bids() noexcept { return bids_; }
    BookSide& asks() noexcept { return asks_; }
    const BookSide& bids() const noexcept { return bids_; }
    const BookSide& asks() const noexcept { return asks_; }

    OrderPool& order_pool() noexcept { return pool_; }
    OrderMap& order_map() noexcept { return map_; }

    /// Get best bid price.
    [[nodiscard]] Price best_bid() const noexcept { return bids_.best_price(); }

    /// Get best ask price.
    [[nodiscard]] Price best_ask() const noexcept { return asks_.best_price(); }

    /// Get spread (ask - bid) in fixed-point.
    [[nodiscard]] Price spread() const noexcept {
        Price bid = best_bid();
        Price ask = best_ask();
        if (bid == NULL_PRICE || ask == NULL_PRICE) return 0;
        return ask - bid;
    }

    /// Total orders in the book.
    [[nodiscard]] uint32_t order_count() const noexcept { return map_.size(); }

private:
    BookSide bids_;
    BookSide asks_;
    OrderPool pool_;
    OrderMap map_;
};

} // namespace hft
