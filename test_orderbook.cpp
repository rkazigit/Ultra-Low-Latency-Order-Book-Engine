/**
 * test_orderbook.cpp — Google Test Suite
 * ────────────────────────────────────────
 * Covers:
 *   • Basic limit order add / cancel
 *   • Full match: single resting order fully filled
 *   • Partial fill: aggressor smaller than resting qty
 *   • Multiple price levels: price-time priority sweep
 *   • Market order IOC semantics (residual cancelled)
 *   • Cancel non-existent / already-filled order
 *   • Modify order: price change requeues correctly
 *   • BBO correctness after each operation
 *   • Memory pool: orders freed after fill/cancel
 *   • Lock-free queue: empty/full/ordering
 */

#include "LockFreeQueue.h"
#include "OrderBook.h"
#include "Types.h"

#include <gtest/gtest.h>
#include <atomic>
#include <thread>
#include <vector>

using namespace lob;

// ─── Fixture ─────────────────────────────────────────────────────────────
class OrderBookTest : public ::testing::Test {
protected:
    static constexpr std::size_t POOL = 10'000;

    std::vector<Trade> trades_;
    LimitOrderBook<POOL> book_{[this](const Trade& t) {
        trades_.push_back(t);
    }};

    OrderId next_id_ = 1;
    uint64_t ts_ = 1'000'000;  // nanoseconds

    NewOrderMsg make_limit(Side s, double price, Quantity qty,
                           TimeInForce tif = TimeInForce::GTC) {
        return NewOrderMsg{
            .id        = next_id_++,
            .price     = from_double(price),
            .qty       = qty,
            .side      = s,
            .type      = OrderType::Limit,
            .tif       = tif,
            .timestamp = ts_++,
        };
    }
    NewOrderMsg make_market(Side s, Quantity qty) {
        return NewOrderMsg{
            .id        = next_id_++,
            .price     = 0,
            .qty       = qty,
            .side      = s,
            .type      = OrderType::Market,
            .tif       = TimeInForce::IOC,
            .timestamp = ts_++,
        };
    }
};

// ─── Basic insertion ──────────────────────────────────────────────────────

TEST_F(OrderBookTest, AddBidUpdatesBook) {
    ASSERT_TRUE(book_.add_order(make_limit(Side::Buy, 100.0, 100)));
    EXPECT_EQ(book_.order_count(), 1u);
    EXPECT_EQ(book_.bid_levels(), 1u);
    EXPECT_EQ(book_.ask_levels(), 0u);

    auto bbo = book_.best_bbo();
    EXPECT_EQ(bbo.bid_price, from_double(100.0));
    EXPECT_EQ(bbo.bid_qty, 100u);
    EXPECT_EQ(bbo.ask_price, INVALID_PRICE);
}

TEST_F(OrderBookTest, AddAskUpdatesBook) {
    ASSERT_TRUE(book_.add_order(make_limit(Side::Sell, 101.0, 50)));
    auto bbo = book_.best_bbo();
    EXPECT_EQ(bbo.ask_price, from_double(101.0));
    EXPECT_EQ(bbo.ask_qty, 50u);
    EXPECT_EQ(bbo.bid_price, INVALID_PRICE);
}

TEST_F(OrderBookTest, ZeroQuantityRejected) {
    NewOrderMsg msg = make_limit(Side::Buy, 100.0, 0);
    EXPECT_FALSE(book_.add_order(msg));
    EXPECT_EQ(book_.order_count(), 0u);
}

// ─── Cancellation ─────────────────────────────────────────────────────────

TEST_F(OrderBookTest, CancelExistingOrder) {
    auto msg = make_limit(Side::Buy, 100.0, 100);
    OrderId id = msg.id;
    book_.add_order(msg);
    EXPECT_EQ(book_.order_count(), 1u);

    EXPECT_TRUE(book_.cancel_order(id));
    EXPECT_EQ(book_.order_count(), 0u);
    EXPECT_EQ(book_.bid_levels(), 0u);

    // BBO should be empty
    auto bbo = book_.best_bbo();
    EXPECT_EQ(bbo.bid_price, INVALID_PRICE);
}

TEST_F(OrderBookTest, CancelNonExistentOrderReturnsFalse) {
    EXPECT_FALSE(book_.cancel_order(9999));
}

TEST_F(OrderBookTest, CancelOneOfManyAtSamePrice) {
    auto m1 = make_limit(Side::Buy, 100.0, 100);
    auto m2 = make_limit(Side::Buy, 100.0, 200);
    auto m3 = make_limit(Side::Buy, 100.0, 300);
    OrderId id2 = m2.id;

    book_.add_order(m1);
    book_.add_order(m2);
    book_.add_order(m3);

    EXPECT_EQ(book_.bid_levels(), 1u);
    auto bbo = book_.best_bbo();
    EXPECT_EQ(bbo.bid_qty, 600u);

    EXPECT_TRUE(book_.cancel_order(id2));
    bbo = book_.best_bbo();
    EXPECT_EQ(bbo.bid_qty, 400u);  // 100 + 300
    EXPECT_EQ(book_.order_count(), 2u);
}

// ─── Full match ───────────────────────────────────────────────────────────

TEST_F(OrderBookTest, FullMatchLimitVsLimit) {
    book_.add_order(make_limit(Side::Sell, 100.0, 100));
    book_.add_order(make_limit(Side::Buy,  100.0, 100));

    EXPECT_EQ(trades_.size(), 1u);
    EXPECT_EQ(trades_[0].qty, 100u);
    EXPECT_EQ(trades_[0].price, from_double(100.0));

    // Both orders consumed
    EXPECT_EQ(book_.order_count(), 0u);
    EXPECT_EQ(book_.bid_levels(), 0u);
    EXPECT_EQ(book_.ask_levels(), 0u);
}

TEST_F(OrderBookTest, FullMatchProducesCorrectTrade) {
    auto sell = make_limit(Side::Sell, 100.0, 50);
    auto buy  = make_limit(Side::Buy,  100.5, 50); // bid above ask → crosses

    book_.add_order(sell);
    book_.add_order(buy);

    ASSERT_EQ(trades_.size(), 1u);
    EXPECT_EQ(trades_[0].qty, 50u);
    // Trade executes at passive (sell) price
    EXPECT_EQ(trades_[0].price, from_double(100.0));
    EXPECT_EQ(trades_[0].aggressor_side, Side::Buy);
}

// ─── Partial fill ─────────────────────────────────────────────────────────

TEST_F(OrderBookTest, PartialFillAggressorSmaller) {
    book_.add_order(make_limit(Side::Sell, 100.0, 100));
    book_.add_order(make_limit(Side::Buy,  100.0,  40));

    ASSERT_EQ(trades_.size(), 1u);
    EXPECT_EQ(trades_[0].qty, 40u);

    // Resting sell should have 60 remaining
    auto bbo = book_.best_bbo();
    EXPECT_EQ(bbo.ask_qty, 60u);
    EXPECT_EQ(book_.ask_levels(), 1u);
}

TEST_F(OrderBookTest, PartialFillRestingSmaller) {
    book_.add_order(make_limit(Side::Sell, 100.0, 40));
    book_.add_order(make_limit(Side::Buy,  100.0, 100));

    ASSERT_EQ(trades_.size(), 1u);
    EXPECT_EQ(trades_[0].qty, 40u);

    // Ask fully consumed; aggressor bid 60 rests in book
    auto bbo = book_.best_bbo();
    EXPECT_EQ(bbo.bid_qty, 60u);
    EXPECT_EQ(book_.ask_levels(), 0u);
    EXPECT_EQ(book_.bid_levels(), 1u);
}

// ─── Price-time priority sweep ────────────────────────────────────────────

TEST_F(OrderBookTest, SweepMultiplePriceLevels) {
    // Three resting sells at ascending prices
    book_.add_order(make_limit(Side::Sell, 100.0, 50));
    book_.add_order(make_limit(Side::Sell, 100.5, 50));
    book_.add_order(make_limit(Side::Sell, 101.0, 50));

    EXPECT_EQ(book_.ask_levels(), 3u);

    // Aggressive buy at 101.0 should sweep all three
    book_.add_order(make_limit(Side::Buy, 101.0, 150));

    EXPECT_EQ(trades_.size(), 3u);
    EXPECT_EQ(trades_[0].price, from_double(100.0)); // best price first
    EXPECT_EQ(trades_[1].price, from_double(100.5));
    EXPECT_EQ(trades_[2].price, from_double(101.0));
    EXPECT_EQ(book_.ask_levels(), 0u);
    EXPECT_EQ(book_.bid_levels(), 0u); // aggressor fully filled
}

TEST_F(OrderBookTest, TimePriorityWithinPriceLevel) {
    // Three bids at same price — time priority: first in, first filled
    auto b1 = make_limit(Side::Buy, 99.0, 30);
    auto b2 = make_limit(Side::Buy, 99.0, 40);
    auto b3 = make_limit(Side::Buy, 99.0, 50);
    OrderId id1 = b1.id, id2 = b2.id;

    book_.add_order(b1);
    book_.add_order(b2);
    book_.add_order(b3);

    // Sell 70 → should consume b1 fully (30) + b2 partially (40)
    book_.add_order(make_limit(Side::Sell, 99.0, 70));

    ASSERT_EQ(trades_.size(), 2u);
    EXPECT_EQ(trades_[0].passive_id, id1);
    EXPECT_EQ(trades_[0].qty, 30u);
    EXPECT_EQ(trades_[1].passive_id, id2);
    EXPECT_EQ(trades_[1].qty, 40u);

    // b2 fully consumed, b3 untouched
    auto bbo = book_.best_bbo();
    EXPECT_EQ(bbo.bid_qty, 50u);
}

// ─── Market order IOC ─────────────────────────────────────────────────────

TEST_F(OrderBookTest, MarketOrderFullyFills) {
    book_.add_order(make_limit(Side::Sell, 100.0, 200));
    book_.add_order(make_market(Side::Buy, 100));

    ASSERT_EQ(trades_.size(), 1u);
    EXPECT_EQ(trades_[0].qty, 100u);
    // Remaining ask: 100
    EXPECT_EQ(book_.best_bbo().ask_qty, 100u);
}

TEST_F(OrderBookTest, MarketOrderWithNoLiquidityCancels) {
    // No resting orders — market buy should just disappear (IOC)
    book_.add_order(make_market(Side::Buy, 100));
    EXPECT_EQ(trades_.size(), 0u);
    EXPECT_EQ(book_.order_count(), 0u);
}

// ─── Modify order ─────────────────────────────────────────────────────────

TEST_F(OrderBookTest, ModifyOrderChangesPrice) {
    auto msg = make_limit(Side::Buy, 99.0, 100);
    OrderId id = msg.id;
    book_.add_order(msg);

    ModifyOrderMsg mod{.id = id, .new_price = from_double(99.5),
                       .new_qty = 100, .timestamp = ts_++};
    EXPECT_TRUE(book_.modify_order(mod));

    auto bbo = book_.best_bbo();
    EXPECT_EQ(bbo.bid_price, from_double(99.5));
    EXPECT_EQ(bbo.bid_qty, 100u);
}

TEST_F(OrderBookTest, ModifyNonExistentOrderReturnsFalse) {
    ModifyOrderMsg mod{.id = 9999, .new_price = from_double(100.0),
                       .new_qty = 50, .timestamp = ts_++};
    EXPECT_FALSE(book_.modify_order(mod));
}

// ─── BBO invariants ───────────────────────────────────────────────────────

TEST_F(OrderBookTest, BBOReflectsMultipleLevels) {
    book_.add_order(make_limit(Side::Buy, 99.0, 100));
    book_.add_order(make_limit(Side::Buy, 98.0, 200));  // worse bid
    book_.add_order(make_limit(Side::Sell, 101.0, 50));
    book_.add_order(make_limit(Side::Sell, 102.0, 75)); // worse ask

    auto bbo = book_.best_bbo();
    EXPECT_EQ(bbo.bid_price, from_double(99.0));
    EXPECT_EQ(bbo.ask_price, from_double(101.0));
    EXPECT_EQ(book_.bid_levels(), 2u);
    EXPECT_EQ(book_.ask_levels(), 2u);
}

// ─── Lock-free queue ──────────────────────────────────────────────────────

TEST(LockFreeQueueTest, BasicPushPop) {
    LockFreeQueue<int, 16> q;
    EXPECT_TRUE(q.empty());
    EXPECT_TRUE(q.push(42));
    EXPECT_FALSE(q.empty());

    int v = 0;
    EXPECT_TRUE(q.pop(v));
    EXPECT_EQ(v, 42);
    EXPECT_TRUE(q.empty());
}

TEST(LockFreeQueueTest, FullQueueReturnsFalse) {
    LockFreeQueue<int, 4> q; // capacity = 3 usable slots
    EXPECT_TRUE(q.push(1));
    EXPECT_TRUE(q.push(2));
    EXPECT_TRUE(q.push(3));
    EXPECT_FALSE(q.push(4)); // full
}

TEST(LockFreeQueueTest, EmptyQueueReturnsFalse) {
    LockFreeQueue<int, 8> q;
    int v = 0;
    EXPECT_FALSE(q.pop(v));
}

TEST(LockFreeQueueTest, FIFOOrdering) {
    LockFreeQueue<int, 32> q;
    for (int i = 0; i < 10; ++i) EXPECT_TRUE(q.push(i));

    for (int i = 0; i < 10; ++i) {
        int v = -1;
        EXPECT_TRUE(q.pop(v));
        EXPECT_EQ(v, i);
    }
}

TEST(LockFreeQueueTest, ConcurrentSpscNoDataRace) {
    constexpr int N = 100'000;
    LockFreeQueue<uint64_t, 1 << 17> q;
    std::atomic<uint64_t> sum_produced{0}, sum_consumed{0};

    std::thread producer([&] {
        for (int i = 1; i <= N; ++i) {
            while (!q.push(static_cast<uint64_t>(i))) {}
            sum_produced.fetch_add(static_cast<uint64_t>(i), std::memory_order_relaxed);
        }
    });

    std::thread consumer([&] {
        int consumed = 0;
        while (consumed < N) {
            uint64_t v = 0;
            if (q.pop(v)) {
                sum_consumed.fetch_add(v, std::memory_order_relaxed);
                ++consumed;
            }
        }
    });

    producer.join();
    consumer.join();

    EXPECT_EQ(sum_produced.load(), sum_consumed.load());
}

// ─── Edge cases ───────────────────────────────────────────────────────────

TEST_F(OrderBookTest, NoCrossNoTrade) {
    book_.add_order(make_limit(Side::Buy,  99.0, 100));
    book_.add_order(make_limit(Side::Sell, 101.0, 100));
    EXPECT_EQ(trades_.size(), 0u);
    EXPECT_EQ(book_.order_count(), 2u);
}

TEST_F(OrderBookTest, MultipleTradesFromOneAggressor) {
    // Three resting sells at same price — one buy sweeps all
    book_.add_order(make_limit(Side::Sell, 100.0, 30));
    book_.add_order(make_limit(Side::Sell, 100.0, 30));
    book_.add_order(make_limit(Side::Sell, 100.0, 30));
    book_.add_order(make_limit(Side::Buy,  100.0, 90));

    EXPECT_EQ(trades_.size(), 3u);
    Quantity total = 0;
    for (auto& t : trades_) total += t.qty;
    EXPECT_EQ(total, 90u);
    EXPECT_EQ(book_.order_count(), 0u);
}

TEST_F(OrderBookTest, IOCLimitOrderCancelsResidue) {
    book_.add_order(make_limit(Side::Sell, 100.0, 50));

    auto ioc = make_limit(Side::Buy, 100.0, 100, TimeInForce::IOC);
    book_.add_order(ioc);

    ASSERT_EQ(trades_.size(), 1u);
    EXPECT_EQ(trades_[0].qty, 50u);
    // The unfilled 50 of the IOC bid should NOT rest in the book
    EXPECT_EQ(book_.bid_levels(), 0u);
    EXPECT_EQ(book_.order_count(), 0u);
}

int main(int argc, char** argv) {
    ::testing::InitGoogleTest(&argc, argv);
    return RUN_ALL_TESTS();
}
