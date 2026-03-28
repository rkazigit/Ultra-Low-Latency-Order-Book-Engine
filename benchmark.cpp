/**
 * benchmark.cpp — Nanosecond-Precision Microbenchmarks
 * ──────────────────────────────────────────────────────
 * Tests:
 *   1. Order insertion (limit order with no match)
 *   2. Order matching  (aggressive crossing order)
 *   3. Order cancellation
 *   4. Best BBO query
 *   5. Lock-free queue throughput (push+pop round-trip)
 *
 * Methodology:
 *   • Each benchmark runs a configurable number of iterations
 *   • Warm-up phase to fill instruction/data caches before measuring
 *   • Uses RDTSC via __builtin_ia32_rdtsc() for CPU-cycle precision
 *     (falls back to std::chrono on non-x86)
 *   • Reports min/median/p99/mean/max latency in nanoseconds
 *   • Assumes ~3 GHz clock for cycle→ns conversion
 */

#include "LockFreeQueue.h"
#include "MatchingEngine.h"
#include "OrderBook.h"
#include "Types.h"

#include <algorithm>
#include <chrono>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <numeric>
#include <string>
#include <vector>

using namespace lob;
using Clock = std::chrono::steady_clock;
using ns    = std::chrono::nanoseconds;

// ─── Timing helpers ───────────────────────────────────────────────────────

static inline uint64_t rdtsc() noexcept {
#if defined(__x86_64__) || defined(__i386__)
    uint32_t lo, hi;
    __asm__ volatile("rdtsc" : "=a"(lo), "=d"(hi));
    return (static_cast<uint64_t>(hi) << 32) | lo;
#else
    return static_cast<uint64_t>(
        std::chrono::duration_cast<ns>(
            Clock::now().time_since_epoch()).count());
#endif
}

static inline uint64_t now_ns() noexcept {
    return static_cast<uint64_t>(
        std::chrono::duration_cast<ns>(
            Clock::now().time_since_epoch()).count());
}

// ─── Statistics ───────────────────────────────────────────────────────────

struct Stats {
    uint64_t min, median, p95, p99, p999, max;
    double   mean;
    std::size_t count;
};

static Stats compute_stats(std::vector<uint64_t>& v) {
    std::sort(v.begin(), v.end());
    Stats s{};
    s.count  = v.size();
    s.min    = v.front();
    s.max    = v.back();
    s.median = v[v.size() / 2];
    s.p95    = v[static_cast<std::size_t>(v.size() * 0.95)];
    s.p99    = v[static_cast<std::size_t>(v.size() * 0.99)];
    s.p999   = v[static_cast<std::size_t>(v.size() * 0.999)];
    s.mean   = static_cast<double>(
        std::accumulate(v.begin(), v.end(), uint64_t{0})) /
        static_cast<double>(v.size());
    return s;
}

static void print_stats(const char* name, const Stats& s) {
    std::printf("\n  ┌─ %s\n", name);
    std::printf("  │  Iterations : %zu\n", s.count);
    std::printf("  │  Mean       : %7.1f ns\n", s.mean);
    std::printf("  │  Min        : %7lu ns\n", s.min);
    std::printf("  │  Median     : %7lu ns\n", s.median);
    std::printf("  │  P95        : %7lu ns\n", s.p95);
    std::printf("  │  P99        : %7lu ns\n", s.p99);
    std::printf("  │  P99.9      : %7lu ns\n", s.p999);
    std::printf("  └─ Max        : %7lu ns\n", s.max);
}

static void separator(char c = '─', int w = 58) {
    for (int i = 0; i < w; ++i) std::putchar(c);
    std::putchar('\n');
}

// ─── Benchmarks ───────────────────────────────────────────────────────────

constexpr std::size_t WARMUP = 10'000;
constexpr std::size_t ITERS  = 100'000;

// 1. Limit order insertion (no crossing — resting order)
void bench_insert() {
    LimitOrderBook<500'000> book;
    std::vector<uint64_t> lats;
    lats.reserve(ITERS);

    OrderId id = 1;
    const Price base_bid = from_double(99.00);

    // Warm-up: fill book with buy orders at different prices
    for (std::size_t i = 0; i < WARMUP; ++i) {
        book.add_order(NewOrderMsg{id++, base_bid - static_cast<Price>(i % 100) * 100,
                                   100, Side::Buy, OrderType::Limit,
                                   TimeInForce::GTC, now_ns()});
    }

    // Measure
    for (std::size_t i = 0; i < ITERS; ++i) {
        const NewOrderMsg msg{id++, base_bid - static_cast<Price>(i % 200) * 100,
                              10, Side::Buy, OrderType::Limit,
                              TimeInForce::GTC, now_ns()};
        const uint64_t t0 = rdtsc();
        book.add_order(msg);
        const uint64_t t1 = rdtsc();
        lats.push_back(t1 - t0);
    }

    // Convert cycles → ns (approx 3 GHz)
    for (auto& l : lats) l = l * 1000 / 3000;

    print_stats("Limit Order Insertion (no match)", compute_stats(lats));
}

// 2. Order matching (market order sweeping the book)
void bench_match() {
    std::vector<uint64_t> lats;
    lats.reserve(ITERS);

    // We rebuild the book for each measurement to have a fresh resting order
    // Use a fixed-size pool — rebuild is the expensive part we want to isolate
    for (std::size_t i = 0; i < WARMUP; ++i) {
        LimitOrderBook<4> book;
        book.add_order({1, from_double(100.0), 100, Side::Sell,
                        OrderType::Limit, TimeInForce::GTC, now_ns()});
        book.add_order({2, from_double(100.0), 100, Side::Buy,
                        OrderType::Market, TimeInForce::IOC, now_ns()});
    }

    for (std::size_t i = 0; i < ITERS; ++i) {
        LimitOrderBook<4> book;
        // Place a resting sell
        book.add_order({1, from_double(100.0), 100, Side::Sell,
                        OrderType::Limit, TimeInForce::GTC, now_ns()});

        // Measure the crossing buy
        const NewOrderMsg aggr{2, from_double(100.0), 50, Side::Buy,
                               OrderType::Market, TimeInForce::IOC, now_ns()};
        const uint64_t t0 = rdtsc();
        book.add_order(aggr);
        const uint64_t t1 = rdtsc();
        lats.push_back((t1 - t0) * 1000 / 3000);
    }

    print_stats("Order Matching (market vs resting limit)", compute_stats(lats));
}

// 3. Order cancellation
void bench_cancel() {
    LimitOrderBook<500'000> book;
    std::vector<uint64_t> lats;
    lats.reserve(ITERS);

    // Pre-populate with resting orders
    std::vector<OrderId> ids;
    ids.reserve(WARMUP + ITERS);
    for (std::size_t i = 0; i < WARMUP + ITERS; ++i) {
        OrderId id = static_cast<OrderId>(i + 1);
        ids.push_back(id);
        book.add_order({id, from_double(100.0 - static_cast<double>(i % 50) * 0.01),
                        100, Side::Buy, OrderType::Limit,
                        TimeInForce::GTC, now_ns()});
    }

    // Measure cancel
    for (std::size_t i = WARMUP; i < WARMUP + ITERS; ++i) {
        const uint64_t t0 = rdtsc();
        book.cancel_order(ids[i]);
        const uint64_t t1 = rdtsc();
        lats.push_back((t1 - t0) * 1000 / 3000);
    }

    print_stats("Order Cancellation", compute_stats(lats));
}

// 4. BBO query
void bench_bbo() {
    LimitOrderBook<10> book;
    // Place a few resting orders
    book.add_order({1, from_double(99.99), 100, Side::Buy,  OrderType::Limit, TimeInForce::GTC, 0});
    book.add_order({2, from_double(100.01), 100, Side::Sell, OrderType::Limit, TimeInForce::GTC, 0});

    std::vector<uint64_t> lats;
    lats.reserve(ITERS * 10);

    volatile BBO bbo; // volatile prevents dead-code elimination
    for (std::size_t i = 0; i < ITERS * 10; ++i) {
        const uint64_t t0 = rdtsc();
        bbo = book.best_bbo();
        const uint64_t t1 = rdtsc();
        lats.push_back((t1 - t0) * 1000 / 3000);
    }
    (void)bbo;

    print_stats("BBO Query", compute_stats(lats));
}

// 5. Lock-free queue round-trip (push + pop)
void bench_queue() {
    LockFreeQueue<uint64_t, 1 << 16> q;
    std::vector<uint64_t> lats;
    lats.reserve(ITERS);

    for (std::size_t i = 0; i < WARMUP; ++i) {
        q.push(uint64_t{i});
        uint64_t v; q.pop(v);
    }

    for (std::size_t i = 0; i < ITERS; ++i) {
        const uint64_t t0 = rdtsc();
        q.push(uint64_t{i});
        uint64_t v; q.pop(v);
        const uint64_t t1 = rdtsc();
        lats.push_back((t1 - t0) * 1000 / 3000);
        (void)v;
    }

    print_stats("Lock-Free Queue Round-Trip (push+pop)", compute_stats(lats));
}

// 6. End-to-end throughput: 1M orders through the async MatchingEngine
void bench_engine_throughput() {
    constexpr std::size_t N = 1'000'000;

    std::atomic<uint64_t> trades{0};
    DefaultMatchingEngine engine{
        [&trades](const Trade&) noexcept {
            trades.fetch_add(1, std::memory_order_relaxed);
        }
    };
    engine.start();

    const auto t0 = Clock::now();

    for (std::size_t i = 0; i < N; ++i) {
        const bool is_buy = i % 2 == 0;
        engine.submit(NewOrderMsg{
            static_cast<OrderId>(i + 1),
            from_double(is_buy ? 99.95 : 100.05),
            100,
            is_buy ? Side::Buy : Side::Sell,
            OrderType::Limit,
            TimeInForce::GTC,
            now_ns(),
        });
    }

    engine.flush();
    engine.stop();

    const auto t1 = Clock::now();
    const double elapsed_s = static_cast<double>(
        std::chrono::duration_cast<ns>(t1 - t0).count()) / 1e9;
    const double mops = static_cast<double>(N) / elapsed_s / 1e6;

    std::printf("\n  ┌─ Async MatchingEngine Throughput (1M orders)\n");
    std::printf("  │  Orders submitted : %zu\n", N);
    std::printf("  │  Orders processed : %lu\n", engine.processed());
    std::printf("  │  Trades executed  : %lu\n", trades.load());
    std::printf("  │  Wall time        : %.3f s\n", elapsed_s);
    std::printf("  └─ Throughput       : %.2f M orders/s\n", mops);
}

// ─── Entry point ──────────────────────────────────────────────────────────

int main() {
    std::printf("\n");
    separator('═', 58);
    std::printf("   LOB ENGINE — MICROBENCHMARK SUITE\n");
    std::printf("   Warm-up: %zu   Iterations: %zu\n", WARMUP, ITERS);
    separator('═', 58);

    bench_insert();
    bench_match();
    bench_cancel();
    bench_bbo();
    bench_queue();
    bench_engine_throughput();

    std::printf("\n");
    separator('═', 58);
    std::printf("   All benchmarks complete.\n");
    separator('═', 58);
    std::printf("\n");

    return 0;
}
