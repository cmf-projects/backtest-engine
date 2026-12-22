#include "population/population.hpp"
#include "fake_tape.hpp"

#include <gtest/gtest.h>

#include <memory>
#include <stdexcept>
#include <tuple>
#include <vector>

namespace population::test {
namespace {
constexpr std::uint64_t kStart = 1'000'000'000;
constexpr std::uint64_t kMs = 1'000'000;

SnapshotEvent Quote(std::uint64_t offset, double ask = 100.01, std::uint64_t qty = 10) {
    SnapshotEvent event;
    event.seq = offset + 1;
    event.ts_ns = kStart + offset;
    event.symbol = "TEST";
    event.bids = {{100.00, 10}};
    event.asks = {{ask, qty}};
    return event;
}

NewOrder Buy(std::uint64_t id = 1, double price = 100.01, std::uint64_t qty = 1,
             std::uint32_t slot = 1, TimeInForce tif = TimeInForce::Day) {
    return {.slot_id = slot, .client_order_id = id, .component_id = "C1",
            .side = Side::Buy, .price = price, .qty = qty, .tif = tif};
}

TEST(SchedulingMixed, JournalExpiryKeepsDatedNamedTape) {
    constexpr auto midnight = 1'767'312'000'000'000'000ULL;  // 2026-01-02 UTC
    const auto first = Quote(midnight - kMs - kStart);
    const auto last = Quote(midnight + kMs - kStart, 102);
    Population pop("NAMED_20260101", 0.01, std::make_unique<FakeTape>(std::vector{first, last}),
                   {{.slot_id = 1, .delta_ns = kMs}});
    ASSERT_TRUE(pop.Observe("J_20260101", 0.01, first));
    pop.StartAt(first.ts_ns);
    (void)pop.MakeTick();

    pop.DropExpired(last.ts_ns);
    EXPECT_EQ(pop.FindComponent("J_20260101"), nullptr);
    ASSERT_NE(pop.FindComponent("NAMED_20260101"), nullptr);
    pop.AdvanceTo(last.ts_ns);
    ASSERT_TRUE(pop.book().present());
    EXPECT_EQ(pop.book().current().ts_ns, last.ts_ns);
    EXPECT_DOUBLE_EQ(pop.book().current().asks.at(0).price, 102);
}

TEST(SchedulingMixed, JournalCannotClaimNamedIdBeforeFirstTapeRow) {
    Population pop("C1", 0.01, std::make_unique<FakeTape>(std::vector{Quote(kMs)}),
                   {{.slot_id = 1, .delta_ns = kMs}});
    EXPECT_THROW(pop.Observe("C1", 0.1, Quote(0, 110)), std::invalid_argument);
    EXPECT_FALSE(pop.book().present());
    pop.StartAt(kStart + kMs);
    ASSERT_TRUE(pop.book().present());
    EXPECT_DOUBLE_EQ(pop.book().tick_size(), 0.01);
    EXPECT_DOUBLE_EQ(pop.book().current().asks.at(0).price, 100.01);
}

// Exercise both entry points: merged Tape and the Observe/AdvanceTo journal API.
class Replay {
public:
    Replay(std::vector<SnapshotEvent> events, bool journal, std::int64_t step,
           std::vector<SlotConfig> slots = {{.slot_id = 1, .delta_ns = kMs}})
        : events_(std::move(events)), journal_(journal) {
        if (journal_) {
            pop = std::make_unique<Population>(std::move(slots));
            pop->Observe("C1", 0.01, events_[index_++]);
            pop->StartAt(events_[0].ts_ns);
        } else {
            pop = std::make_unique<Population>("C1", 0.01,
                std::make_unique<FakeTape>(events_), std::move(slots));
            pop->Start();
        }
        pop->SetStepNs(step);
        (void)pop->MakeTick();
    }

    bool Advance() {
        if (!journal_) return pop->Advance();
        const auto market = index_ < events_.size()
            ? std::optional{events_[index_].ts_ns} : std::nullopt;
        const auto next = pop->NextAdvanceTs(market);
        if (!next) return false;
        while (index_ < events_.size() && events_[index_].ts_ns <= *next) {
            pop->Observe("C1", 0.01, events_[index_++]);
        }
        pop->DropExpired(*next);
        pop->AdvanceTo(*next);
        return true;
    }

    void Submit(NewOrder order) {
        OrderBatch batch;
        batch.orders.push_back(std::move(order));
        ASSERT_FALSE(pop->Submit(batch).HasFailure());
    }

    void Cancel() {
        OrderBatch batch;
        batch.cancels.push_back({.slot_id = 1, .client_order_id = 1});
        ASSERT_FALSE(pop->Submit(batch).HasFailure());
    }

    std::unique_ptr<Population> pop;
private:
    std::vector<SnapshotEvent> events_;
    bool journal_;
    std::size_t index_ = 0;
};

class Scheduling : public ::testing::TestWithParam<std::tuple<bool, std::int64_t>> {
protected:
    Replay Open(std::vector<SnapshotEvent> events) {
        return Replay(std::move(events), std::get<0>(GetParam()), std::get<1>(GetParam()));
    }
};

TEST_P(Scheduling, RedundantSnapshotDoesNotChangeArrivalFill) {
    for (bool moved : {false, true}) {
        for (bool duplicate : {false, true}) {
            SCOPED_TRACE(::testing::Message() << "moved=" << moved << " duplicate=" << duplicate);
            std::vector<SnapshotEvent> events{Quote(0)};
            if (duplicate) events.push_back(Quote(kMs));
            events.push_back(Quote(10 * kMs, moved ? 100.02 : 100.01));
            auto replay = Open(std::move(events));
            replay.Submit(Buy());
            ASSERT_TRUE(replay.Advance());
            const auto tick = replay.pop->MakeTick();
            EXPECT_EQ(tick.pop_ts_ns, kStart + kMs);
            ASSERT_EQ(tick.slots[0].trades.size(), 1u);
            EXPECT_EQ(tick.slots[0].trades[0].exec_type, ExecType::Fill);
            EXPECT_EQ(tick.slots[0].trades[0].qty, 1u);
            EXPECT_DOUBLE_EQ(tick.slots[0].trades[0].price, 100.01);
            EXPECT_TRUE(tick.books.empty());
            EXPECT_EQ(tick.slots[0].n_books, 0u); // clock advance is not fake market data
            while (replay.Advance()) EXPECT_TRUE(replay.pop->MakeTick().slots[0].trades.empty());
        }
    }
}

TEST_P(Scheduling, ArrivalUsesLatestKnownBookAndNotFutureBook) {
    auto replay = Open({Quote(0, 100.03), Quote(kMs / 2, 100.01), Quote(10 * kMs, 100.02)});
    replay.Submit(Buy());
    while (replay.Advance()) {
        const auto tick = replay.pop->MakeTick();
        if (tick.pop_ts_ns < kStart + kMs) {
            EXPECT_TRUE(tick.slots[0].trades.empty());
            continue;
        }
        ASSERT_EQ(tick.pop_ts_ns, kStart + kMs);
        ASSERT_EQ(tick.slots[0].trades.size(), 1u);
        EXPECT_DOUBLE_EQ(tick.slots[0].trades[0].price, 100.01);
        return;
    }
    FAIL() << "arrival tick missing";
}

TEST_P(Scheduling, CancelArrivesBetweenSnapshotsBeforeMarketCross) {
    auto replay = Open({Quote(0), Quote(10 * kMs, 100.00)});
    replay.Submit(Buy(1, 100.00));
    ASSERT_TRUE(replay.Advance());
    EXPECT_EQ(replay.pop->MakeTick().pop_ts_ns, kStart + kMs);
    replay.Cancel();
    ASSERT_TRUE(replay.Advance());
    const auto tick = replay.pop->MakeTick();
    EXPECT_EQ(tick.pop_ts_ns, kStart + 2 * kMs);
    ASSERT_EQ(tick.slots[0].trades.size(), 1u);
    EXPECT_EQ(tick.slots[0].trades[0].exec_type, ExecType::Cancel);
    EXPECT_EQ(replay.pop->SlotBook(1)->LiveCount(), 0u);
    while (replay.Advance()) EXPECT_TRUE(replay.pop->MakeTick().slots[0].trades.empty());
}

TEST_P(Scheduling, MarketAtArrivalIsAppliedBeforeNewOrder) {
    auto replay = Open({Quote(0), Quote(kMs, 100.02), Quote(10 * kMs)});
    replay.Submit(Buy(1, 100.01, 1, 1, TimeInForce::Ioc));
    ASSERT_TRUE(replay.Advance());
    const auto tick = replay.pop->MakeTick();
    EXPECT_EQ(tick.pop_ts_ns, kStart + kMs);
    ASSERT_EQ(tick.slots[0].trades.size(), 1u);
    EXPECT_EQ(tick.slots[0].trades[0].exec_type, ExecType::Cancel);
}

TEST_P(Scheduling, MarketAtCancelArrivalMatchesBeforeCancel) {
    auto replay = Open({Quote(0), Quote(2 * kMs, 100.00), Quote(10 * kMs)});
    replay.Submit(Buy(1, 100.00));
    ASSERT_TRUE(replay.Advance());
    EXPECT_TRUE(replay.pop->MakeTick().slots[0].trades.empty());
    replay.Cancel();
    ASSERT_TRUE(replay.Advance());
    const auto tick = replay.pop->MakeTick();
    EXPECT_EQ(tick.pop_ts_ns, kStart + 2 * kMs);
    ASSERT_EQ(tick.slots[0].trades.size(), 1u);
    EXPECT_EQ(tick.slots[0].trades[0].exec_type, ExecType::Fill);
}

TEST_P(Scheduling, EofDrainsArrivalAndCancelButDoesNotPollRestingOrders) {
    auto replay = Open({Quote(0)});
    replay.Submit(Buy(1, 100.01, 11)); // ten aggressive fills, one lot rests
    ASSERT_TRUE(replay.Advance());
    const auto first = replay.pop->MakeTick();
    EXPECT_EQ(first.pop_ts_ns, kStart + kMs);
    ASSERT_EQ(first.slots[0].trades.size(), 1u);
    EXPECT_EQ(first.slots[0].trades[0].qty, 10u);
    EXPECT_EQ(first.slots[0].trades[0].leaves, 1u);
    replay.Cancel();
    ASSERT_TRUE(replay.Advance());
    const auto second = replay.pop->MakeTick();
    EXPECT_EQ(second.pop_ts_ns, kStart + 2 * kMs);
    ASSERT_EQ(second.slots[0].trades.size(), 1u);
    EXPECT_EQ(second.slots[0].trades[0].exec_type, ExecType::Cancel);
    EXPECT_FALSE(replay.Advance());

    auto resting = Open({Quote(0)});
    resting.Submit(Buy(1, 99.99));
    ASSERT_TRUE(resting.Advance());
    EXPECT_TRUE(resting.pop->MakeTick().slots[0].trades.empty());
    EXPECT_FALSE(resting.Advance());
}

TEST_P(Scheduling, OtherOrderArrivalDoesNotRefillRestingRemainder) {
    auto replay = Open({Quote(0, 100.01, 1), Quote(10 * kMs, 100.02)});
    replay.Submit(Buy(1, 100.01, 2));
    ASSERT_TRUE(replay.Advance());
    const auto first = replay.pop->MakeTick();
    ASSERT_EQ(first.slots[0].trades.size(), 1u);
    EXPECT_EQ(first.slots[0].trades[0].qty, 1u);
    replay.Submit(Buy(2, 99.99));
    ASSERT_TRUE(replay.Advance());
    const auto second = replay.pop->MakeTick();
    EXPECT_EQ(second.pop_ts_ns, kStart + 2 * kMs);
    EXPECT_TRUE(second.slots[0].trades.empty());
    ASSERT_NE(replay.pop->SlotBook(1)->FindLive(1), nullptr);
    EXPECT_EQ(replay.pop->SlotBook(1)->FindLive(1)->leaves, 1u);
}

TEST_P(Scheduling, SessionGapDoesNotSkipArrival) {
    auto replay = Open({Quote(0), Quote(kSessionGapNs + 10 * kMs, 100.02)});
    replay.Submit(Buy());
    ASSERT_TRUE(replay.Advance());
    const auto tick = replay.pop->MakeTick();
    EXPECT_EQ(tick.pop_ts_ns, kStart + kMs);
    ASSERT_EQ(tick.slots[0].trades.size(), 1u);
    EXPECT_EQ(tick.slots[0].trades[0].exec_type, ExecType::Fill);
}

INSTANTIATE_TEST_SUITE_P(TapeAndJournal, Scheduling,
    ::testing::Combine(::testing::Bool(), ::testing::Values(std::int64_t{-1}, std::int64_t{10 * kMs})));

TEST(SchedulingGrid, ArrivalTicksDoNotMoveGrid) {
    for (bool journal : {false, true}) {
        Replay replay({Quote(0), Quote(30 * kMs)}, journal, 10 * kMs);
        replay.Submit(Buy());
        ASSERT_TRUE(replay.Advance());
        EXPECT_EQ(replay.pop->MakeTick().pop_ts_ns, kStart + kMs);
        ASSERT_TRUE(replay.Advance());
        EXPECT_EQ(replay.pop->MakeTick().pop_ts_ns, kStart + 10 * kMs);
        ASSERT_TRUE(replay.Advance());
        EXPECT_EQ(replay.pop->MakeTick().pop_ts_ns, kStart + 20 * kMs);
    }
}

TEST(SchedulingBundle, UnrelatedInstrumentCannotChangeFillTimeOrRefillRemainder) {
    for (bool unrelated : {false, true}) {
        std::vector<ComponentSpec> components;
        components.push_back({"C1", 0.01, std::make_unique<FakeTape>(
            std::vector{Quote(0, 100.01, 1), Quote(10 * kMs, 100.02)})});
        if (unrelated) components.push_back({"C2", 0.01, std::make_unique<FakeTape>(
            std::vector{Quote(0), Quote(2 * kMs, 100.02)})});
        Population pop(std::move(components), {{.slot_id = 1, .delta_ns = kMs}});
        pop.Start();
        (void)pop.MakeTick();
        OrderBatch batch;
        batch.orders.push_back(Buy(1, 100.01, 2));
        ASSERT_FALSE(pop.Submit(batch).HasFailure());
        ASSERT_TRUE(pop.Advance());
        const auto tick = pop.MakeTick();
        EXPECT_EQ(tick.pop_ts_ns, kStart + kMs);
        ASSERT_EQ(tick.slots[0].trades.size(), 1u);
        EXPECT_EQ(tick.slots[0].trades[0].qty, 1u);
        while (pop.Advance()) EXPECT_TRUE(pop.MakeTick().slots[0].trades.empty());
    }
}

TEST(SchedulingSlots, ForeignArrivalDoesNotExposeIntermediateBook) {
    for (bool journal : {false, true}) {
        for (bool foreign_order : {false, true}) {
            Replay replay({Quote(0, 101, 1), Quote(4 * kMs, 100, 1),
                           Quote(6 * kMs, 101, 1), Quote(10 * kMs, 101, 1)},
                          journal, 10 * kMs, {{.slot_id = 1, .delta_ns = kMs},
                                            {.slot_id = 2, .delta_ns = 5 * kMs}});
            replay.Submit(Buy(1, 100));
            if (foreign_order) replay.Submit(Buy(1, 98, 1, 2, TimeInForce::Ioc));
            int ticks = 0;
            while (replay.Advance()) {
                const auto& tick = replay.pop->MakeTick();
                ASSERT_LE(++ticks, 3);
                EXPECT_TRUE(tick.books.empty());
                EXPECT_EQ(tick.slots[0].n_books, 0u);
                EXPECT_TRUE(tick.slots[0].trades.empty());
                if (tick.pop_ts_ns == kStart + 5 * kMs) {
                    ASSERT_EQ(tick.slots[1].n_books, 1u);
                    ASSERT_EQ(tick.slots[1].trades.size(), 1u);
                    EXPECT_EQ(tick.slots[1].trades.front().exec_type, ExecType::Cancel);
                }
            }
            EXPECT_EQ(ticks, foreign_order ? 3 : 2);
            EXPECT_EQ(replay.pop->SlotBook(1)->LiveCount(), 1u);
        }
    }
}

TEST(SchedulingSlots, LastInputConsumedByForeignArrivalStillReachesGrid) {
    for (bool journal : {false, true}) {
        Replay replay({Quote(0, 101), Quote(4 * kMs, 100)}, journal, 10 * kMs,
                      {{.slot_id = 1, .delta_ns = kMs}, {.slot_id = 2, .delta_ns = 5 * kMs}});
        replay.Submit(Buy(1, 100));
        replay.Submit(Buy(1, 98, 1, 2, TimeInForce::Ioc));
        for (auto offset : {kMs, 5 * kMs}) {
            ASSERT_TRUE(replay.Advance());
            const auto& tick = replay.pop->MakeTick();
            EXPECT_EQ(tick.pop_ts_ns, kStart + offset);
            EXPECT_TRUE(tick.slots[0].trades.empty());
        }
        ASSERT_TRUE(replay.Advance());
        const auto& tick = replay.pop->MakeTick();
        EXPECT_EQ(tick.pop_ts_ns, kStart + 10 * kMs);
        ASSERT_EQ(tick.slots[0].trades.size(), 1u);
        EXPECT_EQ(tick.slots[0].trades.front().exec_type, ExecType::Fill);
        EXPECT_FALSE(replay.Advance());
    }
}

TEST(SchedulingGrid, ArrivalDoesNotShortenSessionGap) {
    constexpr auto gap = kSessionGapNs + kMs;
    for (bool journal : {false, true}) {
        Replay replay({Quote(0), Quote(gap, 102), Quote(gap + 100 * kMs, 103)}, journal,
                      100 * kMs, {{.slot_id = 1, .delta_ns = 2 * kMs}});
        replay.Submit(Buy(1, 98, 1, 1, TimeInForce::Ioc));
        for (auto offset : {2 * kMs, gap, gap + 100 * kMs}) {
            ASSERT_TRUE(replay.Advance());
            EXPECT_EQ(replay.pop->MakeTick().pop_ts_ns, kStart + offset);
        }
        EXPECT_FALSE(replay.Advance());
    }
}

TEST(SchedulingJournal, ExpiryCancelsInFlightAndRestingOrdersBeforeEnd) {
    constexpr std::uint64_t start = 1'767'311'999'999'000'000ULL;
    const std::string symbol = "FCEU_SI_20260101_PS";
    Population pop(std::vector<SlotConfig>{{.slot_id = 1, .delta_ns = 2 * kMs},
                                            {.slot_id = 2, .delta_ns = kMs / 2}});
    auto quote = Quote(0);
    quote.ts_ns = start;
    pop.Observe(symbol, 0.01, quote);
    pop.StartAt(start);
    (void)pop.MakeTick();
    OrderBatch batch;
    batch.orders = {Buy(1, 101, 1, 1, TimeInForce::Ioc), Buy(1, 98, 1, 2)};
    for (auto& order : batch.orders) order.component_id = symbol;
    ASSERT_FALSE(pop.Submit(batch).HasFailure());
    for (auto offset : {kMs / 2, 2 * kMs}) {
        const auto next = pop.NextAdvanceTs(std::nullopt);
        ASSERT_EQ(next, start + offset);
        pop.DropExpired(*next);
        pop.AdvanceTo(*next);
        const auto& tick = pop.MakeTick();
        for (const auto& slot : tick.slots) {
            if (offset < kMs) {
                EXPECT_TRUE(slot.trades.empty());
            } else {
                ASSERT_EQ(slot.trades.size(), 1u);
                EXPECT_EQ(slot.trades.front().exec_type, ExecType::Cancel);
                EXPECT_EQ(slot.trades.front().component_id, symbol);
                EXPECT_EQ(pop.SlotBook(slot.slot_id)->LiveCount(), 0u);
            }
        }
    }
    EXPECT_FALSE(pop.NextAdvanceTs(std::nullopt));
}

TEST(SchedulingJournal, ExpiryOnlyDeliversCancelUnlessAnotherArrivalSurvives) {
    // UTC midnight is +5 ms. C1 crosses the resting buy only between grid ticks.
    constexpr auto offset = 1'767'312'000'000'000'000ULL - 5 * kMs - kStart;
    const std::string expiring = "X20260101";
    enum class Arrival { None, Order, Cancel };
    for (bool foreign_order : {false, true}) {
        for (auto arrival : {Arrival::None, Arrival::Order, Arrival::Cancel}) {
            SCOPED_TRACE(::testing::Message() << "foreign=" << foreign_order
                                              << " arrival=" << static_cast<int>(arrival));
            Replay replay({Quote(offset, 101), Quote(offset + 7 * kMs, 100),
                           Quote(offset + 9 * kMs, 101)}, true, 10 * kMs,
                          {{.slot_id = 1, .delta_ns = 4 * kMs},
                           {.slot_id = 2, .delta_ns = 6 * kMs}});
            replay.Submit(Buy(1, 100));
            if (foreign_order) replay.Submit(Buy(1, 98, 1, 2, TimeInForce::Ioc));
            replay.pop->Observe(expiring, 0.01, Quote(offset + 4 * kMs, 101));
            ASSERT_TRUE(replay.Advance());
            ASSERT_EQ(replay.pop->MakeTick().pop_ts_ns, kStart + offset + 4 * kMs);

            OrderBatch batch;
            batch.orders = {Buy(2, 98)};
            batch.orders.front().component_id = expiring;
            if (arrival == Arrival::Order) {
                batch.orders.push_back(Buy(3, 98, 1, 1, TimeInForce::Ioc));
            }
            if (arrival == Arrival::Cancel) batch.cancels.push_back({1, 1});
            ASSERT_FALSE(replay.pop->Submit(batch).HasFailure());

            // A foreign arrival can trigger expiry at +6 instead of +8.
            using Report = std::tuple<std::uint64_t, std::uint64_t, ExecType>;
            std::vector<Report> expected{{(foreign_order ? 6 : 8) * kMs, 2, ExecType::Cancel}};
            if (arrival != Arrival::None) {
                // A valid cancel also observes C1. Matching precedes cancellation.
                expected.emplace_back(8 * kMs, 1, ExecType::Fill);
            }
            if (arrival == Arrival::Order) expected.emplace_back(8 * kMs, 3, ExecType::Cancel);

            std::vector<Report> reports;
            while (replay.Advance()) {
                const auto& tick = replay.pop->MakeTick();
                const auto elapsed = tick.pop_ts_ns - kStart - offset;
                const auto& slot = tick.slots[0];
                if (elapsed == 6 * kMs || arrival == Arrival::None) EXPECT_EQ(slot.n_books, 0u);
                for (const auto& trade : slot.trades) {
                    reports.emplace_back(elapsed, trade.client_order_id, trade.exec_type);
                }
            }
            EXPECT_EQ(reports, expected);
            EXPECT_EQ(replay.pop->SlotBook(1)->LiveCount(), arrival == Arrival::None ? 1u : 0u);
        }
    }
}

TEST(SchedulingSlots, EachSlotArrivesAtItsOwnDelay) {
    Replay replay({Quote(0), Quote(10 * kMs, 100.02)}, false, -1,
                  {{.slot_id = 1, .delta_ns = 2 * kMs}, {.slot_id = 2, .delta_ns = kMs}});
    replay.Submit(Buy(1, 100.01, 1, 1));
    replay.Submit(Buy(1, 100.01, 1, 2));
    ASSERT_TRUE(replay.Advance());
    const auto first = replay.pop->MakeTick();
    EXPECT_EQ(first.pop_ts_ns, kStart + kMs);
    EXPECT_TRUE(first.slots[0].trades.empty());
    ASSERT_EQ(first.slots[1].trades.size(), 1u);
    ASSERT_TRUE(replay.Advance());
    const auto second = replay.pop->MakeTick();
    EXPECT_EQ(second.pop_ts_ns, kStart + 2 * kMs);
    ASSERT_EQ(second.slots[0].trades.size(), 1u);
    EXPECT_TRUE(second.slots[1].trades.empty());
}
} // namespace
} // namespace population::test
