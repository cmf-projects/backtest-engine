#include "population/order.hpp"
#include "population/population.hpp"
#include "population/price_ticks.hpp"

#include "fake_tape.hpp"

#include <gtest/gtest.h>

#include <array>
#include <limits>
#include <memory>
#include <stdexcept>
#include <vector>

using population::ExecType;
using population::Level;
using population::NewOrder;
using population::OrderBatch;
using population::OrderResult;
using population::PassiveFillModel;
using population::Population;
using population::Side;
using population::SlotConfig;
using population::SnapshotEvent;
using population::TimeInForce;
using population::test::FakeTape;

namespace {

SnapshotEvent Ev(std::uint64_t ts_ns, std::uint64_t ask_qty) {
    SnapshotEvent e;
    e.seq = ts_ns;
    e.ts_ns = ts_ns;
    e.symbol = "TEST";
    e.bids = {Level{100.0, 10}};
    e.asks = {Level{101.0, ask_qty}};
    return e;
}

SnapshotEvent Cross(std::uint64_t ts, std::uint64_t qty) {
    auto e = Ev(ts, qty);
    e.bids = {{99.99, 10}};
    e.asks = {{100.0, qty}};
    return e;
}

NewOrder PassiveBuy(std::uint64_t id, std::uint64_t qty, std::uint32_t slot = 1) {
    return {slot, id, "C1", Side::Buy, 100.0, qty, TimeInForce::Day};
}

}  // namespace

TEST(MatchDue, BuyFillsAfterDeltaAgainstAsk) {
    auto tape = std::make_unique<FakeTape>(std::vector<SnapshotEvent>{
        Ev(100, 5),
        Ev(200, 5),
    });
    Population pop("C1", 0.01, std::move(tape),
                   {SlotConfig{.slot_id = 1, .md_lag_ns = 0, .delta_ns = 50}});
    pop.Start();
    (void)pop.MakeTick();  // pop=100, no orders yet

    OrderBatch batch;
    batch.orders.push_back(NewOrder{
        .slot_id = 1,
        .client_order_id = 42,
        .component_id = "C1",
        .side = Side::Buy,
        .price = 101.0,
        .qty = 3,
        .tif = TimeInForce::Day,
    });
    EXPECT_EQ(pop.Submit(batch).order_results[0], OrderResult::Ok);
    // effective_ts = 150; still before next MakeTick at 100 — no second match same ts
    // without Advance. Advance to 200 then match.

    ASSERT_TRUE(pop.Advance());
    const auto tick = pop.MakeTick();
    ASSERT_EQ(tick.slots.size(), 1u);
    ASSERT_EQ(tick.slots[0].trades.size(), 1u);
    EXPECT_EQ(tick.slots[0].trades[0].exec_type, ExecType::Fill);
    EXPECT_EQ(tick.slots[0].trades[0].client_order_id, 42u);
    EXPECT_EQ(tick.slots[0].trades[0].qty, 3u);
    EXPECT_EQ(tick.slots[0].trades[0].leaves, 0u);
    EXPECT_DOUBLE_EQ(tick.slots[0].trades[0].price, 101.0);
    EXPECT_EQ(pop.SlotBook(1)->LiveCount(), 0u);
}

TEST(MatchDue, SlotsIsolatedSameFileLiquidity) {
    auto tape = std::make_unique<FakeTape>(std::vector<SnapshotEvent>{
        Ev(100, 5),
        Ev(200, 5),
    });
    Population pop("C1", 0.01, std::move(tape),
                   {SlotConfig{.slot_id = 1, .md_lag_ns = 0, .delta_ns = 1},
                    SlotConfig{.slot_id = 2, .md_lag_ns = 0, .delta_ns = 1}});
    pop.Start();
    (void)pop.MakeTick();

    OrderBatch batch;
    batch.orders.push_back(NewOrder{1, 1, "C1", Side::Buy, 101.0, 5, TimeInForce::Day});
    batch.orders.push_back(NewOrder{2, 1, "C1", Side::Buy, 101.0, 5, TimeInForce::Day});
    const auto submitted = pop.Submit(batch);
    EXPECT_EQ(submitted.order_results[0], OrderResult::Ok);
    EXPECT_EQ(submitted.order_results[1], OrderResult::Ok);

    ASSERT_TRUE(pop.Advance());
    const auto tick = pop.MakeTick();
    ASSERT_EQ(tick.slots.size(), 2u);
    ASSERT_EQ(tick.slots[0].trades.size(), 1u);
    ASSERT_EQ(tick.slots[1].trades.size(), 1u);
    EXPECT_EQ(tick.slots[0].trades[0].qty, 5u);
    EXPECT_EQ(tick.slots[1].trades[0].qty, 5u);  // same file ask, independent copies
}

TEST(MatchDue, IocCancelsLeftover) {
    auto tape = std::make_unique<FakeTape>(std::vector<SnapshotEvent>{
        Ev(100, 2),
        Ev(200, 2),
    });
    Population pop("C1", 0.01, std::move(tape),
                   {SlotConfig{.slot_id = 1, .md_lag_ns = 0, .delta_ns = 1}});
    pop.Start();
    (void)pop.MakeTick();

    OrderBatch batch;
    batch.orders.push_back(
        NewOrder{1, 9, "C1", Side::Buy, 101.0, 5, TimeInForce::Ioc});
    EXPECT_EQ(pop.Submit(batch).order_results[0], OrderResult::Ok);

    ASSERT_TRUE(pop.Advance());
    const auto tick = pop.MakeTick();
    ASSERT_EQ(tick.slots[0].trades.size(), 2u);
    EXPECT_EQ(tick.slots[0].trades[0].exec_type, ExecType::Fill);
    EXPECT_EQ(tick.slots[0].trades[0].qty, 2u);
    EXPECT_EQ(tick.slots[0].trades[0].leaves, 3u);
    EXPECT_EQ(tick.slots[0].trades[1].exec_type, ExecType::Cancel);
    EXPECT_EQ(pop.SlotBook(1)->LiveCount(), 0u);
}

TEST(MatchDue, RestingBuyFillsAtItsPriceWhenMarketTradesThrough) {
    auto book = [](std::uint64_t ts, double ask) {
        SnapshotEvent e;
        e.seq = ts;
        e.ts_ns = ts;
        e.symbol = "TEST";
        e.bids = {Level{99.0, 10}};
        e.asks = {Level{ask, 5}};
        return e;
    };
    auto tape = std::make_unique<FakeTape>(std::vector<SnapshotEvent>{
        book(100, 101.0),
        book(200, 101.0),
        book(300, 99.5),
    });
    Population pop("C1", 0.01, std::move(tape),
                   {SlotConfig{.slot_id = 1, .md_lag_ns = 0, .delta_ns = 50}});
    pop.Start();
    (void)pop.MakeTick();

    OrderBatch batch;
    batch.orders.push_back(NewOrder{1, 7, "C1", Side::Buy, 100.0, 4, TimeInForce::Day});
    ASSERT_EQ(pop.Submit(batch).order_results[0], OrderResult::Ok);

    ASSERT_TRUE(pop.Advance());  // 150: order arrives and rests inside the spread
    EXPECT_EQ(pop.MakeTick().pop_ts_ns, 150u);
    ASSERT_TRUE(pop.Advance());  // 200, ask still 101, order remains resting
    EXPECT_TRUE(pop.MakeTick().slots[0].trades.empty());
    EXPECT_EQ(pop.SlotBook(1)->LiveCount(), 1u);

    ASSERT_TRUE(pop.Advance());  // 300, ask trades through 100 down to 99.5
    const auto tick = pop.MakeTick();
    ASSERT_EQ(tick.slots[0].trades.size(), 1u);
    EXPECT_EQ(tick.slots[0].trades[0].exec_type, ExecType::Fill);
    EXPECT_EQ(tick.slots[0].trades[0].qty, 4u);
    EXPECT_EQ(tick.slots[0].trades[0].leaves, 0u);
    EXPECT_DOUBLE_EQ(tick.slots[0].trades[0].price, 100.0);
    EXPECT_EQ(pop.SlotBook(1)->LiveCount(), 0u);

    ASSERT_EQ(tick.slots[0].n_books, 1u);
    bool saw_ask = false;
    for (const Level& level : tick.slots[0].books[0].asks) {
        if (level.price == 99.5) {
            saw_ask = true;
            EXPECT_EQ(level.qty, 5u);
        }
    }
    EXPECT_TRUE(saw_ask);
}

TEST(MatchDue, OneVisibleLotFillsOneOfTenAndDuplicatesDoNotRefill) {
    auto other_side = Cross(400, 1);
    other_side.bids[0].qty = 2;
    auto deeper = Cross(500, 1);
    deeper.asks.push_back({101.0, 200});
    auto tape = std::make_unique<FakeTape>(std::vector{
        Ev(100, 1), Cross(200, 1), Cross(300, 1), other_side, deeper,
        Cross(600, 3), Cross(700, 1), Ev(800, 5), Cross(900, 7)});
    Population pop("C1", 0.01, std::move(tape),
                   {{.slot_id = 1, .delta_ns = 10, .impact_lambda = 1.0}});
    pop.Start();
    (void)pop.MakeTick();
    OrderBatch batch;
    batch.orders.push_back(PassiveBuy(1, 10));
    ASSERT_FALSE(pop.Submit(batch).HasFailure());
    ASSERT_TRUE(pop.Advance());  // Arrival, before the first cross.
    EXPECT_TRUE(pop.MakeTick().slots[0].trades.empty());

    for (const auto [ts, qty, leaves] : std::vector<std::array<std::uint64_t, 3>>{
             {200, 1, 9}, {300, 0, 9}, {400, 0, 9}, {500, 0, 9},
             {600, 2, 7}, {700, 0, 7}, {800, 0, 7}, {900, 7, 0}}) {
        SCOPED_TRACE(ts);
        ASSERT_TRUE(pop.Advance());
        const auto& tick = pop.MakeTick();
        EXPECT_EQ(tick.pop_ts_ns, ts);
        const auto& trades = tick.slots[0].trades;
        if (qty == 0) {
            EXPECT_TRUE(trades.empty());
        } else {
            ASSERT_EQ(trades.size(), 1u);
            EXPECT_EQ(trades[0].exec_type, ExecType::Fill);
            EXPECT_EQ(trades[0].qty, qty);
            EXPECT_EQ(trades[0].leaves, leaves);
            EXPECT_DOUBLE_EQ(trades[0].price, 100.0);
        }
        if (leaves) {
            ASSERT_NE(pop.SlotBook(1)->FindLive(1), nullptr);
            EXPECT_EQ(pop.SlotBook(1)->FindLive(1)->leaves, leaves);
        }
    }
    EXPECT_EQ(pop.SlotBook(1)->LiveCount(), 0u);
}

TEST(MatchDue, PricesRoundingToOneTickShareOneBudgetAcrossSnapshots) {
    auto split = [](std::uint64_t ts, std::uint64_t qty) {
        auto snap = Cross(ts, 1);
        snap.asks = {{99.998, 1}, {99.999, qty}, {100.02, 8}};
        return snap;
    };
    auto tape = std::make_unique<FakeTape>(std::vector{
        Ev(100, 1), split(200, 4), split(300, 4), Cross(400, 5), split(500, 6)});
    Population pop("C1", 0.01, std::move(tape), {{.slot_id = 1, .delta_ns = 10}});
    pop.Start();
    (void)pop.MakeTick();
    OrderBatch batch;
    batch.orders = {PassiveBuy(1, 10)};
    ASSERT_FALSE(pop.Submit(batch).HasFailure());
    ASSERT_TRUE(pop.Advance());
    EXPECT_TRUE(pop.MakeTick().slots[0].trades.empty());
    ASSERT_TRUE(pop.Advance());
    const auto& first = pop.MakeTick().slots[0].trades;
    ASSERT_EQ(first.size(), 1u);
    EXPECT_EQ(first[0].qty, 5u);
    EXPECT_EQ(first[0].leaves, 5u);
    ASSERT_TRUE(pop.Advance());  // Identical split.
    EXPECT_TRUE(pop.MakeTick().slots[0].trades.empty());
    ASSERT_TRUE(pop.Advance());  // Same total at the rounded price.
    EXPECT_TRUE(pop.MakeTick().slots[0].trades.empty());
    ASSERT_TRUE(pop.Advance());  // Total size grows from five to seven.
    const auto& increase = pop.MakeTick().slots[0].trades;
    ASSERT_EQ(increase.size(), 1u);
    EXPECT_EQ(increase[0].qty, 2u);
    EXPECT_EQ(increase[0].leaves, 3u);
}

TEST(MatchDue, RejectsOverflowWhenPricesRoundToOneTick) {
    auto snap = Ev(100, 1);
    snap.bids = {{100.002, std::numeric_limits<std::uint64_t>::max()}, {100.001, 1}};
    Population pop(std::vector<SlotConfig>{{.slot_id = 1, .delta_ns = 10}});
    EXPECT_THROW(pop.Observe("C1", 0.01, snap), std::overflow_error);
}

TEST(MatchDue, PassiveBudgetIsFifoAndPrivateToEachSlot) {
    auto tape = std::make_unique<FakeTape>(std::vector{Ev(100, 5), Cross(200, 1), Cross(300, 3)});
    Population pop("C1", 0.01, std::move(tape),
                   {{.slot_id = 1, .delta_ns = 10}, {.slot_id = 2, .delta_ns = 10},
                    {.slot_id = 3, .delta_ns = 10, .passive_fill = PassiveFillModel::FullCross}});
    pop.Start();
    (void)pop.MakeTick();
    OrderBatch batch;
    batch.orders = {PassiveBuy(1, 2), PassiveBuy(2, 4), PassiveBuy(1, 4, 2), PassiveBuy(1, 4, 3)};
    ASSERT_FALSE(pop.Submit(batch).HasFailure());
    ASSERT_TRUE(pop.Advance());
    (void)pop.MakeTick();
    ASSERT_TRUE(pop.Advance());
    const auto& first = pop.MakeTick();
    for (const auto& slot : first.slots) {
        ASSERT_EQ(slot.trades.size(), 1u);
        EXPECT_EQ(slot.trades[0].client_order_id, 1u);
        EXPECT_EQ(slot.trades[0].qty, slot.slot_id == 3 ? 4u : 1u);
    }
    ASSERT_TRUE(pop.Advance());
    const auto& second = pop.MakeTick().slots[0].trades;
    ASSERT_EQ(second.size(), 2u);
    EXPECT_EQ(second[0].client_order_id, 1u);
    EXPECT_EQ(second[0].qty, 1u);
    EXPECT_EQ(second[0].leaves, 0u);
    EXPECT_EQ(second[1].client_order_id, 2u);
    EXPECT_EQ(second[1].qty, 1u);
    EXPECT_EQ(second[1].leaves, 3u);
}

TEST(MatchDue, OtherSlotArrivalDoesNotResetPassiveVolumeBetweenGridTicks) {
    auto quote = [](std::uint64_t ts, double ask) {
        auto snap = Ev(ts, 1);
        snap.bids = {{99.0, 1}};
        snap.asks = {{ask, 1}};
        return snap;
    };
    for (bool other_arrival : {false, true}) {
        SCOPED_TRACE(other_arrival);
        auto tape = std::make_unique<FakeTape>(std::vector{
            quote(100, 101), quote(200, 100), quote(250, 101), quote(300, 100)});
        Population pop("C1", 1.0, std::move(tape),
                       {{.slot_id = 1, .delta_ns = 10, .impact_lambda = 1e-5},
                        {.slot_id = 2, .delta_ns = 50, .impact_lambda = 1e-5}});
        pop.SetStepNs(100);
        pop.Start();
        (void)pop.MakeTick();
        OrderBatch batch;
        batch.orders = {PassiveBuy(1, 2)};
        ASSERT_FALSE(pop.Submit(batch).HasFailure());
        ASSERT_TRUE(pop.Advance());  // DAY rests at 110.
        EXPECT_TRUE(pop.MakeTick().slots[0].trades.empty());
        ASSERT_TRUE(pop.Advance());
        const auto& first = pop.MakeTick();
        ASSERT_EQ(first.pop_ts_ns, 200u);
        const auto& trades = first.slots[0].trades;
        ASSERT_EQ(trades.size(), 1u);
        EXPECT_EQ(trades[0].exec_type, ExecType::Fill);
        EXPECT_EQ(trades[0].qty, 1u);
        EXPECT_EQ(trades[0].leaves, 1u);

        if (other_arrival) {
            batch.orders = {{2, 1, "C1", Side::Buy, 90.0, 1, TimeInForce::Ioc}};
            ASSERT_FALSE(pop.Submit(batch).HasFailure());
            ASSERT_TRUE(pop.Advance());
            const auto& middle = pop.MakeTick();
            ASSERT_EQ(middle.pop_ts_ns, 250u);
            EXPECT_TRUE(middle.slots[0].trades.empty());
            ASSERT_EQ(middle.slots[1].trades.size(), 1u);
            EXPECT_EQ(middle.slots[1].trades[0].exec_type, ExecType::Cancel);
        }
        ASSERT_TRUE(pop.Advance());
        const auto& last = pop.MakeTick();
        ASSERT_EQ(last.pop_ts_ns, 300u);
        EXPECT_TRUE(last.slots[0].trades.empty());
        ASSERT_NE(pop.SlotBook(1)->FindLive(1), nullptr);
        EXPECT_EQ(pop.SlotBook(1)->FindLive(1)->leaves, 1u);
    }
}

TEST(MatchDue, PassiveAndAggressiveShareTheEventWithoutDoubleImpact) {
    auto tape = std::make_unique<FakeTape>(std::vector{Ev(100, 1), Cross(200, 2)});
    Population pop("C1", 0.01, std::move(tape),
                   {{.slot_id = 1, .delta_ns = 50, .impact_lambda = 1e-15}});
    pop.Start();
    (void)pop.MakeTick();
    OrderBatch batch;
    batch.orders = {PassiveBuy(1, 1)};
    ASSERT_FALSE(pop.Submit(batch).HasFailure());
    ASSERT_TRUE(pop.Advance());
    EXPECT_TRUE(pop.MakeTick().slots[0].trades.empty());

    batch.orders = {{1, 2, "C1", Side::Buy, 100.0, 2, TimeInForce::Fok},
                    {1, 3, "C1", Side::Buy, 100.0, 2, TimeInForce::Ioc}};
    ASSERT_FALSE(pop.Submit(batch).HasFailure());
    ASSERT_TRUE(pop.Advance());
    const auto& trades = pop.MakeTick().slots[0].trades;
    ASSERT_EQ(trades.size(), 4u);
    EXPECT_EQ(trades[0].client_order_id, 1u);
    EXPECT_EQ(trades[0].qty, 1u);
    EXPECT_EQ(trades[1].client_order_id, 2u);
    EXPECT_EQ(trades[1].exec_type, ExecType::Cancel);
    EXPECT_EQ(trades[2].client_order_id, 3u);
    EXPECT_EQ(trades[2].qty, 1u);
    EXPECT_EQ(trades[3].exec_type, ExecType::Cancel);
    EXPECT_EQ(pop.SlotImpact(1)->EatenAt(Side::Sell, population::PriceToTicks(100.0, 0.01)), 1.0);
}

TEST(MatchDue, PassiveSellUsesCrossingBidsAtLimitThenCancelsRemainder) {
    auto cross = Ev(200, 1);
    cross.bids = {{100.75, 1}, {100.50, 2}, {100.25, 6}};
    auto tape = std::make_unique<FakeTape>(std::vector{Ev(100, 1), cross});
    Population pop("C1", 0.01, std::move(tape), {{.slot_id = 1, .delta_ns = 50}});
    pop.Start();
    (void)pop.MakeTick();
    OrderBatch order;
    order.orders = {{1, 1, "C1", Side::Sell, 100.50, 4, TimeInForce::Day}};
    ASSERT_FALSE(pop.Submit(order).HasFailure());
    ASSERT_TRUE(pop.Advance());
    EXPECT_TRUE(pop.MakeTick().slots[0].trades.empty());
    OrderBatch cancel;
    cancel.cancels.push_back({1, 1});
    ASSERT_FALSE(pop.Submit(cancel).HasFailure());
    ASSERT_TRUE(pop.Advance());
    const auto& trades = pop.MakeTick().slots[0].trades;
    ASSERT_EQ(trades.size(), 2u);
    EXPECT_EQ(trades[0].qty, 3u);
    EXPECT_EQ(trades[0].leaves, 1u);
    EXPECT_DOUBLE_EQ(trades[0].price, 100.50);
    EXPECT_EQ(trades[1].exec_type, ExecType::Cancel);
    EXPECT_EQ(pop.SlotBook(1)->LiveCount(), 0u);
}

TEST(MatchDue, JournalUsesLastMatchedBookAcrossFoldedRowsAndImpactRecovery) {
    Population pop(std::vector<SlotConfig>{{.slot_id = 1, .delta_ns = 10, .impact_lambda = 1.0}});
    pop.Observe("C1", 0.01, Cross(100, 1));
    pop.StartAt(100);
    (void)pop.MakeTick();
    OrderBatch order;
    order.orders = {PassiveBuy(1, 10)};
    ASSERT_FALSE(pop.Submit(order).HasFailure());
    pop.AdvanceTo(110);
    const auto& arrival = pop.MakeTick().slots[0].trades;
    ASSERT_EQ(arrival.size(), 1u);
    EXPECT_EQ(arrival[0].qty, 1u);

    // The impact has fully recovered at 200. The tape has added no new volume.
    pop.Observe("C1", 0.01, Cross(200, 1));
    pop.AdvanceTo(200);
    EXPECT_TRUE(pop.MakeTick().slots[0].trades.empty());
    // Two rows folded into the next observation represent a single net increase.
    pop.Observe("C1", 0.01, Cross(250, 4));
    pop.Observe("C1", 0.01, Cross(275, 4));
    pop.AdvanceTo(300);
    const auto& trades = pop.MakeTick().slots[0].trades;
    ASSERT_EQ(trades.size(), 1u);
    EXPECT_EQ(trades[0].qty, 3u);
    EXPECT_EQ(trades[0].leaves, 6u);
}
