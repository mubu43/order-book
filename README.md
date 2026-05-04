# Project 4: Limit Order Book — Matching Engine

A high-performance limit order book with price-time priority matching, designed for HFT systems where every nanosecond matters.

## Key Performance Targets

| Metric | Target | Design |
|--------|--------|--------|
| Throughput | >2M orders/sec | Single-threaded, zero-allocation hot path |
| Latency (P99) | <10 μs | No locks, no syscalls, no branching on hot path |
| Memory allocations | 0 per order | Pre-allocated pool + intrusive lists |
| Determinism | Bit-identical | Same input → same trades, always |

## Architecture

```
┌─────────────────────────────────────────────────────────────────┐
│                     Matching Engine                               │
│                                                                   │
│  ┌──────────────┐      ┌──────────────────────────────────────┐ │
│  │ OrderMessage  │─────▶│ process_order()                      │ │
│  │ (40 bytes)    │      │                                      │ │
│  └──────────────┘      │  ┌────────┐   ┌────────┐            │ │
│                         │  │ADD     │   │CANCEL  │ MODIFY      │ │
│                         │  └───┬────┘   └───┬────┘             │ │
│                         │      │            │                   │ │
│                         │      ▼            ▼                   │ │
│  ┌──────────────────────┼────────────────────────────────────┐ │ │
│  │                Order Book                                  │ │ │
│  │                                                            │ │ │
│  │  ┌─────────────────┐       ┌─────────────────┐           │ │ │
│  │  │   BID Side       │       │   ASK Side       │           │ │ │
│  │  │   (descending)   │       │   (ascending)    │           │ │ │
│  │  │                  │       │                  │           │ │ │
│  │  │ $100.00 [800]   │◀─BBO─▶│ $100.01 [1000]  │           │ │ │
│  │  │ $ 99.99 [1200]  │       │ $100.02 [500]   │           │ │ │
│  │  │ $ 99.98 [600]   │       │ $100.03 [300]   │           │ │ │
│  │  └─────────────────┘       └─────────────────┘           │ │ │
│  │                                                            │ │ │
│  │  ┌─────────────┐  ┌─────────────┐                        │ │ │
│  │  │ OrderPool    │  │ OrderMap     │                        │ │ │
│  │  │ (mmap'd)     │  │ (hash table) │                        │ │ │
│  │  └─────────────┘  └─────────────┘                        │ │ │
│  └────────────────────────────────────────────────────────────┘ │ │
│                         │                                        │ │
│                         ▼                                        │ │
│  ┌──────────────────────────────────────────────────────────────┘ │
│  │ TradeMessage (48 bytes) → trade callback / SPSC output queue   │
│  └────────────────────────────────────────────────────────────────┘
└───────────────────────────────────────────────────────────────────┘
```

## Data Structure Design

### Price Representation

Fixed-point integer: `Price = real_price × 10000`

```
$150.25 → 1,502,500 (int64_t)
$0.01   → 100       (minimum tick)
```

Why: Floating-point has rounding errors. In finance, `0.1 + 0.2 ≠ 0.3` is unacceptable. Fixed-point gives exact arithmetic with integer speed.

### Price-Indexed Array (O(1) Price Level Lookup)

```
levels_[price_to_index(price)] → PriceLevel at that price
```

Instead of a tree (O(log n)), we pre-allocate an array covering the entire price range. This gives:
- **O(1) price level lookup** (array indexing)
- **O(1) best price** (linked list head)
- **No allocations** (all levels pre-exist)

Trade-off: Uses ~30 MB per side (200K levels × ~80 bytes each), but modern servers have plenty of L3 cache.

### Intrusive Doubly-Linked Lists

Orders within a price level use **intrusive** linked lists (pointers embedded in the Order struct):

```cpp
struct Order {
    // ...order data...
    Order* prev;       // Previous order in the level (intrusive)
    Order* next;       // Next order in the level (intrusive)
    void*  price_level; // Back-pointer for O(1) cancel
};
```

Why intrusive:
- **Zero allocations**: No `std::list` node allocation
- **O(1) remove**: Given a pointer to the Order, unlink in constant time
- **Cache-friendly**: Order data + list pointers in one cache line

### OrderPool (Pre-Allocated Arena)

```
┌──────────────────────────────────────────┐
│  mmap'd Order array (1M × 80 bytes)      │
│  [Order][Order][Order]...[Order]          │
│                                           │
│  Free list (stack): [5][2][7][...]        │
│  alloc() → pop from stack → O(1)         │
│  dealloc() → push to stack → O(1)        │
└──────────────────────────────────────────┘
```

- `mmap` with `MAP_POPULATE` → pages pre-faulted, no TLB misses during trading
- Free-list stack → O(1) allocation without `malloc`
- 1M orders × 80 bytes = 80 MB (covers any realistic book depth)

### OrderMap (Open-Addressing Hash Table)

For O(1) cancel/modify by order ID:

```
┌────────────────────────────────────────────┐
│  entries_[hash(id) & mask] → (OrderId, Order*)  │
│                                            │
│  • Open addressing + linear probing        │
│  • Power-of-2 capacity → bitwise modulo    │
│  • splitmix64 hash function                │
│  • Robin Hood re-insertion on delete        │
└────────────────────────────────────────────┘
```

## Matching Algorithm

### Price-Time Priority

```
process_order(ADD, BUY, $100.05, 300):
  1. Walk ASK side from best (lowest) price upward
  2. At each price level ≤ $100.05:
     a. Walk orders head→tail (FIFO = time priority)
     b. Fill as much as possible
     c. Emit TradeMessage for each fill
     d. Remove fully filled passive orders
  3. If aggressor has remaining qty, rest it in BID book
```

### Order Lifecycle

```
ADD    → try_match() → rest remainder in book
CANCEL → O(1) lookup via OrderMap → remove from level → deallocate
MODIFY → cancel old → add new (atomic from the book's perspective)
```

## File Structure

```
project4-order-book/
├── include/
│   ├── order.h              # Core types: Price, Order, PriceLevel, messages
│   ├── order_book.h         # OrderPool, OrderMap, BookSide, OrderBook
│   └── matching_engine.h    # MatchingEngine: process_order, try_match
├── src/
│   └── main.cpp             # Tests + benchmarks (7 scenarios)
├── tools/
│   ├── order_generator.cpp  # Generates realistic order flow (binary output)
│   └── replay_test.cpp      # Determinism verification (N runs, bit-compare)
├── CMakeLists.txt
└── README.md
```

## Building

```bash
mkdir build && cd build
cmake .. -DCMAKE_BUILD_TYPE=Release
make -j$(nproc)
```

### Build targets

| Target | Description |
|--------|-------------|
| `matching_engine_demo` | Main demo: correctness tests + benchmarks |
| `order_generator` | Realistic order flow generator |
| `replay_test` | Determinism verification tool |

### Debug build (with sanitizers)

```bash
cmake .. -DCMAKE_BUILD_TYPE=Debug
make -j$(nproc)
# AddressSanitizer + UndefinedBehaviorSanitizer enabled
```

## Usage

### Run demo and benchmarks

```bash
./matching_engine_demo
```

Runs 7 tests:
1. **Basic matching** — BUY meets SELL, verifies trade output
2. **Price-time priority** — Multi-level matching, FIFO within level
3. **Cancel** — Add then cancel, verify book empty
4. **Book display** — Visual ASCII order book
5. **Throughput** — 1M orders, measures orders/sec
6. **Latency** — 100K orders with P50/P90/P99/P99.9 percentiles
7. **Determinism** — 10 runs × 50K orders, bit-identical check

### Generate order flow

```bash
# Generate 5M orders, save to file for replay
./order_generator -n 5000000 -o orders.bin

# Generate with custom parameters
./order_generator -n 10000000 -p 150.00 -r 5.00 -s 12345

# Just benchmark the engine (no file output)
./order_generator -n 20000000
```

### Verify determinism

```bash
# First generate orders
./order_generator -n 1000000 -o orders.bin

# Then replay N times and verify bit-identical output
./replay_test -f orders.bin -r 20

# Verbose mode (print first few trades)
./replay_test -f orders.bin -r 5 -v
```

## Performance Characteristics

### Why this is fast

| Technique | Benefit |
|-----------|---------|
| Pre-allocated OrderPool (mmap) | Zero malloc/free during trading |
| Price-indexed array | O(1) price level lookup (no tree traversal) |
| Intrusive linked lists | O(1) insert/remove, no node allocation |
| Open-addressing hash map | O(1) cancel by ID, cache-friendly probing |
| Fixed-point prices | Integer arithmetic, no FP rounding |
| Single-threaded design | No atomics, no locks on the critical path |
| `MAP_POPULATE` | Pages pre-faulted, no page faults during trading |
| `__builtin_expect` | Branch hints for unlikely error paths |

### Memory layout

```
Component            Size         Access Pattern
─────────────────────────────────────────────────
OrderPool            ~80 MB       Random (order alloc/dealloc)
OrderMap             ~24 MB       Random (hash lookups)
BookSide (bids)      ~30 MB       Sequential (walk levels)
BookSide (asks)      ~30 MB       Sequential (walk levels)
─────────────────────────────────────────────────
Total                ~164 MB      (all mmap'd, pre-faulted)
```

## Integration with Other Projects

This is the capstone project. In a production HFT system:

```
Network Thread (Project 3)         Matching Thread (Project 4)
┌───────────────┐                 ┌───────────────────┐
│ UDP multicast │                 │ MatchingEngine     │
│ recv + parse  │── SPSC Queue ──▶│ process_order()   │
│ (Project 3)   │   (Project 2)   │                   │
└───────────────┘                 │ ┌───────────────┐ │
                                   │ │ OrderPool      │ │
                                   │ │ (Project 1     │ │
                                   │ │  concept)      │ │
                                   │ └───────────────┘ │
                                   │         │         │
                                   │         ▼         │
                                   │  TradeMessage     │
                                   └────────┬──────────┘
                                            │
                                   SPSC Queue (Project 2)
                                            │
                                            ▼
                                   Risk / Reporting Thread
```

- **Project 1** (Arena Allocator): OrderPool uses the same mmap + free-list pattern
- **Project 2** (SPSC Queue): Orders arrive and trades depart via lock-free queues
- **Project 3** (UDP Handler): Network thread decodes market data into OrderMessages

## Building from Scratch — Learning Path

### Step 1: Core Types (`order.h`)

Start with the data structures. Define `Price` as `int64_t`, decide on fixed-point representation (×10000), then define `Order` as an intrusive list node.

**Key decisions:**
- Fixed-point vs floating-point (choose fixed)
- Separate Order struct from OrderMessage (wire format ≠ book format)
- Intrusive pointers (prev/next embedded in Order)

### Step 2: Price Level + Intrusive List

Implement `PriceLevel` with `push_back()` and `remove()`. This is the fundamental building block — a doubly-linked list where given a pointer to any node, you can remove it in O(1).

**Test:** Create a PriceLevel, add 5 orders, remove the middle one, verify chain integrity.

### Step 3: BookSide with Price-Indexed Array

Pre-allocate an array of 200K PriceLevel objects. Map price → index with simple division. Maintain a sorted linked list of *active* levels.

**Key insight:** The array gives O(1) lookup; the sorted linked list gives O(1) best price. Both are needed.

### Step 4: OrderPool + OrderMap

Implement the free-list allocator (pool) and open-addressing hash map. These eliminate all dynamic allocation.

**Test:** Allocate 1M orders, look them up by ID, deallocate all. Zero syscalls.

### Step 5: Matching Logic

The actual matching is simple once the data structures exist:
1. Walk the opposite side from best price
2. At each level, consume orders head-to-tail (FIFO)
3. Emit a trade for each fill
4. Remove filled orders, reduce partial fills

### Step 6: Integration + Benchmarking

Wire everything together. The `process_order()` method is the single entry point — it handles ADD/CANCEL/MODIFY uniformly.

## Design Decisions & Trade-offs

| Decision | Rationale | Alternative |
|----------|-----------|-------------|
| Price-indexed array vs Red-Black tree | O(1) vs O(log n) lookup; worth the memory for HFT | `std::map` (too slow) |
| Intrusive lists vs `std::list` | Zero allocation, better cache locality | `std::list` (allocates per node) |
| Open-addressing hash vs `std::unordered_map` | Predictable latency, no rehashing in hot path | `std::unordered_map` (amortized, not worst-case) |
| Single-threaded engine | No locks = no tail latency spikes | Multi-threaded with fine-grained locks |
| mmap + MAP_POPULATE | Pre-fault all pages; no page faults during trading | malloc + mlock |
| Fixed-point prices | Exact arithmetic, bit-reproducible | `double` (rounding errors break determinism) |
| 40-byte OrderMessage | Fits in one cache line; trivially copyable | Larger message with string fields |

## Correctness Guarantees

1. **Price-time priority**: Best price always fills first. Within a price level, earliest order fills first (FIFO).
2. **No self-trade**: (Extendable via aggressor/passive ID check)
3. **Determinism**: Identical input sequence produces identical output trades, byte-for-byte, across unlimited runs.
4. **No memory leaks**: All orders returned to pool; mmap'd memory released in destructors.
5. **No UB**: Sanitizers enabled in debug builds (ASan + UBSan).
