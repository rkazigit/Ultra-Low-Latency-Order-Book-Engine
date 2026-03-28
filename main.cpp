/**
 * main.cpp — Order Book Simulation
 * ──────────────────────────────────
 * Simulates 1,000,000 order operations:
 *   • Mixed limit orders (bid + ask) at realistic prices
 *   • Random cancellations (~20% of live orders)
 *   • Crossed prices to trigger matches
 *   • Per-operation latency via std::chrono::steady_clock
 *
 * Reports:
 *   • Average latency per operation (ns)
 *   • Total throughput (million ops/sec)
 *   • Trade count and total volume
 *   • Final order book depth
 */

#include "MatchingEngine.h"
#include "OrderBook.h"
#include "Types.h"

#include <algorithm>
#include <chrono>
#include <cstdint>
#include <cstdio>
#include <iomanip>
#include <iostream>
#include <random>
#include <vector>

using namespace lob;
using Clock = std::chrono::steady_clock;
using ns    = std::chrono::nanoseconds;

// ─── Helpers ──────────────────────────────────────────────────────────────

static uint64_t now_ns() noexcept {
    return static_cast<uint64_t>(
        std::chrono::duration_cast<ns>(
            Clock::now().time_since_epoch()).count());
}

// Pretty-print numbers with thousands separators
static std::string fmt(uint64_t n) {
    auto s = std::to_string(n);
    std::string out;
    int cnt = 0;
    for (auto it = s.rbegin(); it != s.rend(); ++it) {
        if (cnt && cnt % 3 == 0) out += ',';
        out += *it;
        ++cnt;
    }
    std::reverse(out.begin(), out.end());
    return out;
}

static void print_separator(char c = '─', int w = 62) {
    for (int i = 0; i < w; ++i) std::putchar(c);
    std::putchar('\n');
}

// ─── Simulation ───────────────────────────────────────────────────────────

int main() {
    constexpr std::size_t N_ORDERS     = 1'000'000;
    constexpr double      MID_PRICE    = 100.0;
    constexpr double      TICK_SIZE    = 0.01;
    constexpr double      HALF_SPREAD  = 0.05;
    constexpr int         PRICE_TICKS  = 20;  // ±20 ticks around mid

    std::printf("\n");
    print_separator('═');
    std::printf("   ULTRA-LOW LATENCY LIMIT ORDER BOOK ENGINE\n");
    std::printf("   Simulating %s order operations\n", fmt(N_ORDERS).c_str());
    print_separator('═');
    std::printf("\n");

    // ── Trade counter ──────────────────────────────────────────────────
    std::atomic<uint64_t> trade_count{0};

    // ── Construct book (direct, no async thread for latency measurement)
    LimitOrderBook<N_ORDERS + 100> book{
        [&trade_count](const Trade& t) noexcept {
            trade_count.fetch_add(1, std::memory_order_relaxed);
        }
    };

    // ── Random number generator ────────────────────────────────────────
    std::mt19937_64 rng{42};
    std::uniform_int_distribution<int>  price_dist(-PRICE_TICKS, PRICE_TICKS);
    std::uniform_int_distribution<int>  qty_dist(1, 200);
    std::uniform_real_distribution<>    action_dist(0.0, 1.0);
    std::bernoulli_distribution         side_dist(0.5);

    // ── Pre-generate order IDs and live-order pool for cancels ────────
    std::vector<OrderId> live_orders;
    live_orders.reserve(50'000);

    // ── Latency tracking ───────────────────────────────────────────────
    std::vector<uint64_t> latencies;
    latencies.reserve(N_ORDERS);

    OrderId next_id = 1;

    std::printf("  Running simulation...\n\n");
    const auto wall_start = Clock::now();

    // ── Main loop ──────────────────────────────────────────────────────
    for (std::size_t i = 0; i < N_ORDERS; ++i) {
        const double action = action_dist(rng);
        const auto   t_start = Clock::now();

        if (action < 0.70 || live_orders.empty()) {
            // ── 70%: New limit order ───────────────────────────────────
            const bool   is_buy  = side_dist(rng);
            const int    tick    = price_dist(rng);

            // Bids slightly below mid, asks slightly above
            double base = is_buy ? MID_PRICE - HALF_SPREAD
                                 : MID_PRICE + HALF_SPREAD;
            double price_dbl = base + tick * TICK_SIZE;
            if (price_dbl <= 0) price_dbl = TICK_SIZE;

            const OrderId id  = next_id++;
            const auto    msg = NewOrderMsg{
                .id        = id,
                .price     = from_double(price_dbl),
                .qty       = static_cast<Quantity>(qty_dist(rng)),
                .side      = is_buy ? Side::Buy : Side::Sell,
                .type      = OrderType::Limit,
                .tif       = TimeInForce::GTC,
                .timestamp = now_ns(),
            };
            book.add_order(msg);
            live_orders.push_back(id);

        } else if (action < 0.90) {
            // ── 20%: Cancel a random live order ───────────────────────
            std::uniform_int_distribution<std::size_t>
                pick(0, live_orders.size() - 1);
            const std::size_t idx = pick(rng);
            book.cancel_order(live_orders[idx]);
            live_orders.erase(live_orders.begin() + static_cast<long>(idx));

        } else {
            // ── 10%: Market order (aggressive — causes matches) ────────
            const bool is_buy = side_dist(rng);
            const auto msg    = NewOrderMsg{
                .id        = next_id++,
                .price     = 0,
                .qty       = static_cast<Quantity>(qty_dist(rng)),
                .side      = is_buy ? Side::Buy : Side::Sell,
                .type      = OrderType::Market,
                .tif       = TimeInForce::IOC,
                .timestamp = now_ns(),
            };
            book.add_order(msg);
        }

        const auto t_end = Clock::now();
        latencies.push_back(static_cast<uint64_t>(
            std::chrono::duration_cast<ns>(t_end - t_start).count()));
    }

    const auto wall_end = Clock::now();
    const double wall_ns = static_cast<double>(
        std::chrono::duration_cast<ns>(wall_end - wall_start).count());

    // ── Compute statistics ─────────────────────────────────────────────
    std::sort(latencies.begin(), latencies.end());
    const uint64_t lat_min  = latencies.front();
    const uint64_t lat_max  = latencies.back();
    const uint64_t lat_med  = latencies[latencies.size() / 2];
    const uint64_t lat_p95  = latencies[static_cast<std::size_t>(latencies.size() * 0.95)];
    const uint64_t lat_p99  = latencies[static_cast<std::size_t>(latencies.size() * 0.99)];
    const uint64_t lat_p999 = latencies[static_cast<std::size_t>(latencies.size() * 0.999)];

    double avg = 0;
    for (auto l : latencies) avg += static_cast<double>(l);
    avg /= static_cast<double>(latencies.size());

    const double throughput_mops = static_cast<double>(N_ORDERS) / wall_ns * 1e3;

    // ── Final BBO ─────────────────────────────────────────────────────
    auto bbo = book.best_bbo();

    // ── Print report ──────────────────────────────────────────────────
    print_separator();
    std::printf("  PERFORMANCE RESULTS\n");
    print_separator();
    std::printf("  %-35s %12s ns\n", "Avg latency / operation:",
                fmt(static_cast<uint64_t>(avg)).c_str());
    std::printf("  %-35s %12s ns\n", "Median latency:",         fmt(lat_med).c_str());
    std::printf("  %-35s %12s ns\n", "Min latency:",            fmt(lat_min).c_str());
    std::printf("  %-35s %12s ns\n", "P95 latency:",            fmt(lat_p95).c_str());
    std::printf("  %-35s %12s ns\n", "P99 latency:",            fmt(lat_p99).c_str());
    std::printf("  %-35s %12s ns\n", "P99.9 latency:",          fmt(lat_p999).c_str());
    std::printf("  %-35s %12s ns\n", "Max latency:",            fmt(lat_max).c_str());
    std::printf("  %-35s %12.3f M ops/s\n", "Throughput:", throughput_mops);

    print_separator();
    std::printf("  ORDER BOOK STATISTICS\n");
    print_separator();
    std::printf("  %-35s %12s\n", "Total orders submitted:",  fmt(N_ORDERS).c_str());
    std::printf("  %-35s %12s\n", "Resting orders (live):",   fmt(book.order_count()).c_str());
    std::printf("  %-35s %12s\n", "Trades executed:",         fmt(trade_count.load()).c_str());
    std::printf("  %-35s %12s\n", "Total volume traded:",     fmt(book.total_volume()).c_str());
    std::printf("  %-35s %12s\n", "Bid price levels:",        fmt(book.bid_levels()).c_str());
    std::printf("  %-35s %12s\n", "Ask price levels:",        fmt(book.ask_levels()).c_str());

    print_separator();
    std::printf("  TOP OF BOOK (BBO)\n");
    print_separator();
    if (bbo.bid_price != INVALID_PRICE)
        std::printf("  Best Bid: $%.4f  (qty %s)\n",
                    to_double(bbo.bid_price), fmt(bbo.bid_qty).c_str());
    if (bbo.ask_price != INVALID_PRICE)
        std::printf("  Best Ask: $%.4f  (qty %s)\n",
                    to_double(bbo.ask_price), fmt(bbo.ask_qty).c_str());

    if (bbo.bid_price != INVALID_PRICE && bbo.ask_price != INVALID_PRICE) {
        std::printf("  Spread  : $%.4f\n",
                    to_double(bbo.ask_price - bbo.bid_price));
    }

    print_separator();
    std::printf("  BID DEPTH (top 5)\n");
    print_separator();
    std::printf("  %-12s %12s\n", "Price", "Quantity");
    for (auto& [price, qty] : book.bid_depth(5)) {
        std::printf("  $%-11.4f %12s\n", to_double(price), fmt(qty).c_str());
    }

    std::printf("\n");
    print_separator();
    std::printf("  ASK DEPTH (top 5)\n");
    print_separator();
    std::printf("  %-12s %12s\n", "Price", "Quantity");
    for (auto& [price, qty] : book.ask_depth(5)) {
        std::printf("  $%-11.4f %12s\n", to_double(price), fmt(qty).c_str());
    }

    std::printf("\n");
    print_separator('═');
    std::printf("  Wall-clock time: %.3f seconds\n", wall_ns / 1e9);
    print_separator('═');
    std::printf("\n");

    return 0;
}
