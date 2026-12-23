#include "../include/OrderBook.h"
#include <cassert>
#include <iostream>
#include <iomanip>
#include <sstream>
#include <stdexcept>
#include <vector>

// ─── Simple test harness ──────────────────────────────────────────────────────
int passed = 0, failed = 0;

#define TEST(name) void test_##name()
#define RUN(name) do { \
    std::cout << "  [TEST] " << std::left << std::setw(40) << #name; \
    try { test_##name(); std::cout << "PASS\n"; ++passed; } \
    catch (std::exception& e) { std::cout << "FAIL: " << e.what() << "\n"; ++failed; } \
} while(0)

#define ASSERT(cond) if(!(cond)) throw std::runtime_error("Assert failed: " #cond)
#define ASSERT_EQ(a,b) if((a)!=(b)) { \
    std::ostringstream _o; _o << "Expected " << (b) << " got " << (a); \
    throw std::runtime_error(_o.str()); }

// ─── Tests ────────────────────────────────────────────────────────────────────

TEST(basic_bid_ask) {
    OrderBook book("TEST");
    book.addOrder(Side::BUY,  10000, 100);
    book.addOrder(Side::SELL, 10100, 100);
    ASSERT_EQ(book.bestBid(), 10000);
    ASSERT_EQ(book.bestAsk(), 10100);
    auto sp = book.spread();
    ASSERT(sp.has_value());
    ASSERT_EQ(*sp, 100);
}

TEST(full_match) {
    OrderBook book("TEST");
    int trades = 0;
    book.onTrade([&](const Trade& t) {
        ++trades;
        ASSERT_EQ(t.qty, 50);
        ASSERT_EQ(t.price, 10000);
    });
    book.addOrder(Side::SELL, 10000, 50);
    book.addOrder(Side::BUY,  10000, 50);
    ASSERT_EQ(trades, 1);
    ASSERT_EQ(book.bestBid(), 0);  // book is clear
    ASSERT_EQ(book.bestAsk(), 0);
}

TEST(partial_match) {
    OrderBook book("TEST");
    int trades = 0;
    book.onTrade([&](const Trade&) { ++trades; });
    book.addOrder(Side::SELL, 10000, 100);
    book.addOrder(Side::BUY,  10000, 60);
    ASSERT_EQ(trades, 1);
    ASSERT(book.bestAsk() == 10000);  // 40 qty still resting
}

TEST(cancel_order) {
    OrderBook book("TEST");
    auto id = book.addOrder(Side::BUY, 9900, 100).id;
    ASSERT_EQ(book.bestBid(), 9900);
    bool ok = book.cancelOrder(id);
    ASSERT(ok);
    ASSERT_EQ(book.bestBid(), 0);
}

TEST(cancel_level_qty_accounting) {
    // Case 1: cancel smaller order (5) from 5 + 7 at same price -> expect 7
    {
        OrderBook book("TEST");
        auto id5 = book.addOrder(Side::BUY, 10000, 5).id;
        book.addOrder(Side::BUY, 10000, 7);
        ASSERT(book.cancelOrder(id5));

        auto bids = book.topBids(1);
        ASSERT_EQ(bids.size(), (size_t)1);
        ASSERT_EQ(bids[0].price, 10000);
        ASSERT_EQ(bids[0].orders, 1);
        ASSERT_EQ(bids[0].qty, (Quantity)7);
    }

    // Case 2: cancel larger order (7) from 5 + 7 at same price -> expect 5
    // With double-subtraction, 12 - 7 - 7 underflows uint64_t.
    {
        OrderBook book("TEST");
        book.addOrder(Side::BUY, 10000, 5);
        auto id7 = book.addOrder(Side::BUY, 10000, 7).id;
        ASSERT(book.cancelOrder(id7));

        auto bids = book.topBids(1);
        ASSERT_EQ(bids.size(), (size_t)1);
        ASSERT_EQ(bids[0].price, 10000);
        ASSERT_EQ(bids[0].orders, 1);
        ASSERT_EQ(bids[0].qty, (Quantity)5);
    }
}

TEST(price_priority) {
    // Better-priced orders should trade first
    OrderBook book("TEST");
    std::vector<Price> tradePrices;
    book.onTrade([&](const Trade& t) { tradePrices.push_back(t.price); });

    book.addOrder(Side::SELL, 10100, 50);
    book.addOrder(Side::SELL, 10050, 50);  // better ask – should fill first
    book.addOrder(Side::BUY,  10200, 100); // aggressive buyer

    ASSERT_EQ(tradePrices.size(), (size_t)2);
    ASSERT_EQ(tradePrices[0], 10050);  // lowest ask first
    ASSERT_EQ(tradePrices[1], 10100);
}

TEST(time_priority_fifo) {
    OrderBook book("TEST");
    std::vector<OrderId> filledIds;
    book.onOrderUpdate([&](const Order& o) {
        if (o.status == OrderStatus::FILLED) filledIds.push_back(o.id);
    });

    auto id1 = book.addOrder(Side::SELL, 10000, 50).id;
    auto id2 = book.addOrder(Side::SELL, 10000, 50).id;  // same price, later
    book.addOrder(Side::BUY, 10000, 50);              // fills one

    ASSERT(!filledIds.empty());
    ASSERT_EQ(filledIds[0], id1);   // first-in, first-filled
    (void)id2;
}

TEST(ioc_order) {
    OrderBook book("TEST");
    book.addOrder(Side::SELL, 10100, 50);
    // IOC at 10050 can't cross – should be cancelled, not resting
    book.addOrder(Side::BUY, 10050, 100, OrderType::IOC);
    ASSERT_EQ(book.bestBid(), 0);   // IOC shouldn't rest
}

TEST(ioc_partial_fill_cancels_remainder) {
    OrderBook book("TEST");
    int trades = 0;
    Quantity filled = 0;
    book.onTrade([&](const Trade& t) { ++trades; filled += t.qty; });

    book.addOrder(Side::SELL, 10000, 40);
    book.addOrder(Side::BUY, 10000, 100, OrderType::IOC);

    ASSERT_EQ(trades, 1);
    ASSERT_EQ(filled, (Quantity)40);
    ASSERT_EQ(book.bestAsk(), 0);
    ASSERT_EQ(book.bestBid(), 0);
    ASSERT(book.topBids(1).empty());
}

TEST(zero_qty_order_does_not_rest_or_trade) {
    OrderBook book("TEST");
    int trades = 0;
    book.onTrade([&](const Trade&) { ++trades; });

    auto r1 = book.addOrder(Side::BUY, 10000, 0);
    auto r2 = book.addOrder(Side::SELL, 10000, 0);

    ASSERT(r1.status == OrderStatus::REJECTED);
    ASSERT_EQ(r1.id, (OrderId)0);
    ASSERT(r2.status == OrderStatus::REJECTED);
    ASSERT_EQ(r2.id, (OrderId)0);
    ASSERT_EQ(book.totalOrders(), (uint64_t)0);
    ASSERT_EQ(trades, 0);
    ASSERT_EQ(book.bestBid(), 0);
    ASSERT_EQ(book.bestAsk(), 0);
    ASSERT(book.topBids(1).empty());
    ASSERT(book.topAsks(1).empty());
}

TEST(order_result_statuses) {
    OrderBook book("TEST");

    auto rest = book.addOrder(Side::SELL, 10000, 50);
    ASSERT(rest.id != 0);
    ASSERT(rest.status == OrderStatus::NEW);

    auto partialRest = book.addOrder(Side::BUY, 10000, 80);
    ASSERT(partialRest.id != 0);
    ASSERT(partialRest.status == OrderStatus::PARTIAL);

    auto filled = book.addOrder(Side::SELL, 10000, 30);
    ASSERT(filled.id != 0);
    ASSERT(filled.status == OrderStatus::FILLED);

    auto iocCancel = book.addOrder(Side::BUY, 9900, 10, OrderType::IOC);
    ASSERT(iocCancel.id != 0);
    ASSERT(iocCancel.status == OrderStatus::CANCELLED);

    auto fokCancel = book.addOrder(Side::BUY, 9900, 10, OrderType::FOK);
    ASSERT(fokCancel.id != 0);
    ASSERT(fokCancel.status == OrderStatus::CANCELLED);

    auto mktCancel = book.addOrder(Side::BUY, 0, 10, OrderType::MARKET);
    ASSERT(mktCancel.id != 0);
    ASSERT(mktCancel.status == OrderStatus::CANCELLED);
}

TEST(spread_edge_cases) {
    OrderBook book("TEST");
    ASSERT(!book.spread().has_value());

    auto bidId = book.addOrder(Side::BUY, 10000, 10).id;
    ASSERT(!book.spread().has_value());

    book.addOrder(Side::SELL, 10025, 10);
    auto sp = book.spread();
    ASSERT(sp.has_value());
    ASSERT_EQ(*sp, 25);

    ASSERT(book.cancelOrder(bidId));
    ASSERT(!book.spread().has_value());
}

TEST(modify_order_semantics) {
    // Unknown ID rejected cleanly
    {
        OrderBook book("TEST");
        auto res = book.modifyOrder(999, 10000, 10);
        ASSERT(res.status == OrderStatus::REJECTED);
        ASSERT_EQ(res.id, (OrderId)0);
    }

    // newQty == 0 cancels existing order
    {
        OrderBook book("TEST");
        auto id = book.addOrder(Side::BUY, 10000, 10).id;
        auto res = book.modifyOrder(id, 10000, 0);
        ASSERT(res.status == OrderStatus::CANCELLED);
        ASSERT_EQ(res.id, id);
        ASSERT_EQ(book.bestBid(), 0);
    }

    // Qty decrease at same price preserves FIFO priority & updates totalQty
    {
        OrderBook book("TEST");
        std::vector<OrderId> filledIds;
        book.onOrderUpdate([&](const Order& o) {
            if (o.status == OrderStatus::FILLED) filledIds.push_back(o.id);
        });
        auto id1 = book.addOrder(Side::SELL, 10000, 20).id;
        auto id2 = book.addOrder(Side::SELL, 10000, 20).id;
        auto mod = book.modifyOrder(id1, 10000, 10);
        ASSERT_EQ(mod.id, id1);
        ASSERT(mod.status == OrderStatus::NEW);
        ASSERT_EQ(book.topAsks(1)[0].qty, (Quantity)30);

        book.addOrder(Side::BUY, 10000, 10);
        ASSERT(!filledIds.empty());
        ASSERT_EQ(filledIds[0], id1);
        ASSERT_EQ(book.topAsks(1)[0].qty, (Quantity)20);
        (void)id2;
    }

    // Qty increase at same price loses FIFO priority, keeps same OrderId
    {
        OrderBook book("TEST");
        std::vector<OrderId> filledIds;
        book.onOrderUpdate([&](const Order& o) {
            if (o.status == OrderStatus::FILLED) filledIds.push_back(o.id);
        });
        auto id1 = book.addOrder(Side::SELL, 10000, 10).id;
        auto id2 = book.addOrder(Side::SELL, 10000, 10).id;
        auto mod = book.modifyOrder(id1, 10000, 15);
        ASSERT_EQ(mod.id, id1);
        ASSERT(mod.status == OrderStatus::NEW);
        ASSERT_EQ(book.topAsks(1)[0].qty, (Quantity)25);

        book.addOrder(Side::BUY, 10000, 10);
        ASSERT(!filledIds.empty());
        ASSERT_EQ(filledIds[0], id2);
    }

    // Non-crossing price change moves order and keeps same OrderId
    {
        OrderBook book("TEST");
        auto id = book.addOrder(Side::BUY, 10000, 10).id;
        auto mod = book.modifyOrder(id, 10010, 12);
        ASSERT_EQ(mod.id, id);
        ASSERT(mod.status == OrderStatus::NEW);
        ASSERT_EQ(book.bestBid(), 10010);
        ASSERT_EQ(book.topBids(1)[0].qty, (Quantity)12);
    }

    // Crossing price change matches aggressively, rests remainder, keeps same OrderId
    {
        OrderBook book("TEST");
        OrderId buyTradeId = 0;
        book.onTrade([&](const Trade& t) { buyTradeId = t.buyOrderId; });
        book.addOrder(Side::SELL, 10050, 6);
        auto bidId = book.addOrder(Side::BUY, 10000, 10).id;

        auto mod = book.modifyOrder(bidId, 10050, 10);
        ASSERT_EQ(mod.id, bidId);
        ASSERT(mod.status == OrderStatus::PARTIAL);
        ASSERT_EQ(buyTradeId, bidId);
        ASSERT_EQ(book.bestAsk(), 0);
        ASSERT_EQ(book.bestBid(), 10050);
        ASSERT_EQ(book.topBids(1)[0].qty, (Quantity)4);
    }
}

TEST(caller_supplied_order_id) {
    OrderBook book("TEST");

    // Invalid ID (0) rejected without mutating book or counters
    auto bad = book.addOrder(kInvalidOrderId, Side::BUY, 10000, 10);
    ASSERT(bad.status == OrderStatus::REJECTED);
    ASSERT_EQ(bad.id, kInvalidOrderId);
    ASSERT_EQ(book.totalOrders(), (uint64_t)0);
    ASSERT_EQ(book.bestBid(), 0);

    // Valid explicit ID rests cleanly
    auto ok = book.addOrder(42, Side::BUY, 10000, 10);
    ASSERT(ok.status == OrderStatus::NEW);
    ASSERT_EQ(ok.id, (OrderId)42);
    ASSERT_EQ(book.totalOrders(), (uint64_t)1);

    // Duplicate live ID rejected without mutating book or counters
    auto dup = book.addOrder(42, Side::SELL, 9990, 20);
    ASSERT(dup.status == OrderStatus::REJECTED);
    ASSERT_EQ(dup.id, kInvalidOrderId);
    ASSERT_EQ(book.totalOrders(), (uint64_t)1);
    ASSERT_EQ(book.bestAsk(), 0);
    ASSERT_EQ(book.topBids(1)[0].qty, (Quantity)10);

    // Reuse after cancel succeeds
    ASSERT(book.cancelOrder(42));
    auto reuseCancel = book.addOrder(42, Side::SELL, 10050, 15);
    ASSERT(reuseCancel.status == OrderStatus::NEW);
    ASSERT_EQ(reuseCancel.id, (OrderId)42);

    // Reuse after fill succeeds
    auto fillRes = book.addOrder(99, Side::BUY, 10050, 15);
    ASSERT(fillRes.status == OrderStatus::FILLED);
    auto reuseFill = book.addOrder(42, Side::BUY, 10000, 5);
    ASSERT(reuseFill.status == OrderStatus::NEW);
    ASSERT_EQ(reuseFill.id, (OrderId)42);
}

TEST(callback_reentrancy_guard) {
    // Re-entrant mutators inside callbacks are rejected cleanly without corruption
    {
        OrderBook book("TEST");
        OrderStatus reAddStatus = OrderStatus::NEW;
        bool reCancelOk = true;
        OrderStatus reModStatus = OrderStatus::NEW;

        auto askId = book.addOrder(Side::SELL, 10000, 10).id;
        book.onTrade([&](const Trade&) {
            reAddStatus = book.addOrder(Side::BUY, 10000, 5).status;
            reCancelOk  = book.cancelOrder(askId);
            reModStatus = book.modifyOrder(askId, 10010, 5).status;
        });

        book.addOrder(Side::BUY, 10000, 10);
        ASSERT(reAddStatus == OrderStatus::REJECTED);
        ASSERT(!reCancelOk);
        ASSERT(reModStatus == OrderStatus::REJECTED);
        ASSERT_EQ(book.bestBid(), 0);
        ASSERT_EQ(book.bestAsk(), 0);
    }

    // Guard resets cleanly via RAII even if callback throws
    {
        OrderBook book("TEST");
        bool throwOnce = true;
        book.onTrade([&](const Trade&) {
            if (throwOnce) {
                throwOnce = false;
                throw std::runtime_error("boom");
            }
        });

        book.addOrder(Side::SELL, 10000, 10);
        bool caught = false;
        try {
            book.addOrder(Side::BUY, 10000, 10);
        } catch (const std::runtime_error&) {
            caught = true;
        }
        ASSERT(caught);

        // Subsequent mutations must work normally
        auto post = book.addOrder(Side::BUY, 9900, 5);
        ASSERT(post.id != 0);
        ASSERT(post.status == OrderStatus::NEW);
        ASSERT_EQ(book.bestBid(), 9900);
    }
}

TEST(fok_all_or_nothing) {
    // (a) Insufficient liquidity (only 5 available for FOK 10) -> no fill, untouched
    {
        OrderBook book("TEST");
        int trades = 0;
        book.onTrade([&](const Trade&) { ++trades; });
        book.addOrder(Side::SELL, 10000, 5);
        book.addOrder(Side::BUY, 10000, 10, OrderType::FOK);
        ASSERT_EQ(trades, 0);
        auto asks = book.topAsks(1);
        ASSERT_EQ(asks.size(), (size_t)1);
        ASSERT_EQ(asks[0].price, 10000);
        ASSERT_EQ(asks[0].qty, (Quantity)5);
        ASSERT_EQ(book.bestBid(), 0);
    }

    // (b) 6 at limit + 10 above limit -> only 6 crossable, no fill, untouched
    {
        OrderBook book("TEST");
        int trades = 0;
        book.onTrade([&](const Trade&) { ++trades; });
        book.addOrder(Side::SELL, 10000, 6);
        book.addOrder(Side::SELL, 10010, 10);
        book.addOrder(Side::BUY, 10000, 10, OrderType::FOK);
        ASSERT_EQ(trades, 0);
        auto asks = book.topAsks(2);
        ASSERT_EQ(asks.size(), (size_t)2);
        ASSERT_EQ(asks[0].price, 10000);
        ASSERT_EQ(asks[0].qty, (Quantity)6);
        ASSERT_EQ(asks[1].price, 10010);
        ASSERT_EQ(asks[1].qty, (Quantity)10);
        ASSERT_EQ(book.bestBid(), 0);
    }

    // (c) 6 + 4 at/below limit -> fully fills, book cleared
    {
        OrderBook book("TEST");
        int trades = 0;
        Quantity filled = 0;
        book.onTrade([&](const Trade& t) { ++trades; filled += t.qty; });
        book.addOrder(Side::SELL, 9990, 6);
        book.addOrder(Side::SELL, 10000, 4);
        book.addOrder(Side::BUY, 10000, 10, OrderType::FOK);
        ASSERT_EQ(trades, 2);
        ASSERT_EQ(filled, (Quantity)10);
        ASSERT_EQ(book.bestAsk(), 0);
        ASSERT_EQ(book.bestBid(), 0);
    }
}

TEST(market_order) {
    OrderBook book("TEST");
    int trades = 0;
    book.onTrade([&](const Trade&) { ++trades; });
    book.addOrder(Side::SELL, 10000, 100);
    book.addOrder(Side::BUY,  0, 100, OrderType::MARKET);
    ASSERT_EQ(trades, 1);
}

TEST(market_unfilled_does_not_rest) {
    // Case 1: Empty book -> MARKET BUY must not rest
    {
        OrderBook book("TEST");
        book.addOrder(Side::BUY, 0, 10, OrderType::MARKET);
        ASSERT_EQ(book.bestBid(), 0);
        ASSERT(book.topBids(1).empty());
    }

    // Case 2: Thin book (SELL qty 5) -> MARKET BUY qty 10 clears ask and
    // unfilled remainder must not rest on bid side
    {
        OrderBook book("TEST");
        book.addOrder(Side::SELL, 10000, 5);
        book.addOrder(Side::BUY, 0, 10, OrderType::MARKET);
        ASSERT_EQ(book.bestAsk(), 0);
        ASSERT_EQ(book.bestBid(), 0);
        ASSERT(book.topBids(1).empty());
    }
}

TEST(multi_level_exhaustion) {
    OrderBook book("TEST");
    int trades = 0;
    Quantity filled = 0;
    book.onTrade([&](const Trade& t) { ++trades; filled += t.qty; });

    book.addOrder(Side::SELL, 10000, 30);
    book.addOrder(Side::SELL, 10010, 30);
    book.addOrder(Side::SELL, 10020, 30);
    book.addOrder(Side::BUY,  10050, 90);  // should sweep all 3 levels

    ASSERT_EQ(trades, 3);
    ASSERT_EQ(filled, 90);
    ASSERT_EQ(book.bestAsk(), 0);
}

TEST(throughput_5k) {
    // Verify 5000 ops/sec capability (just a speed check, no assertions on time)
    OrderBook book("BENCH");
    const int N = 10000;
    auto t0 = nowNs();
    for (int i = 0; i < N; ++i) {
        Price p = 10000 + (i % 40 - 20);
        Side  s = (i % 2 == 0) ? Side::BUY : Side::SELL;
        book.addOrder(s, p, 10 + (i % 90));
    }
    auto t1 = nowNs();
    double secs = (t1 - t0) / 1e9;
    double ops  = N / secs;
    std::cout << " (" << (uint64_t)ops << " ops/s) ";
    ASSERT(ops > 5000);  // should easily exceed 5k
}

// ─── Main ──────────────────────────────────────────────────────────────────────
int main() {
    std::cout << "\n╔══════════════════════════════════════════╗\n";
    std::cout << "║     ORDER BOOK TEST SUITE                ║\n";
    std::cout << "╚══════════════════════════════════════════╝\n\n";

    RUN(basic_bid_ask);
    RUN(full_match);
    RUN(partial_match);
    RUN(cancel_order);
    RUN(cancel_level_qty_accounting);
    RUN(price_priority);
    RUN(time_priority_fifo);
    RUN(ioc_order);
    RUN(ioc_partial_fill_cancels_remainder);
    RUN(zero_qty_order_does_not_rest_or_trade);
    RUN(order_result_statuses);
    RUN(spread_edge_cases);
    RUN(modify_order_semantics);
    RUN(caller_supplied_order_id);
    RUN(callback_reentrancy_guard);
    RUN(fok_all_or_nothing);
    RUN(market_order);
    RUN(market_unfilled_does_not_rest);
    RUN(multi_level_exhaustion);
    RUN(throughput_5k);

    std::cout << "\n──────────────────────────────────────────\n";
    std::cout << "  Results: " << passed << " passed, " << failed << " failed\n";
    std::cout << "──────────────────────────────────────────\n\n";

    return (failed > 0) ? 1 : 0;
}
