#include "population/order.hpp"
#include "population/population.hpp"
#include "population/price_ticks.hpp"
#include "population/tick.hpp"

#include "fake_tape.hpp"

#include <gtest/gtest.h>

#include <initializer_list>
#include <memory>
#include <vector>

using population::BookPatchKind;
using population::ExecType;
using population::kSessionGapNs;
using population::Level;
using population::TicksToPrice;
using population::NewOrder;
using population::OrderBatch;
using population::OrderResult;
using population::Population;
using population::Side;
using population::SlotConfig;
using population::SnapshotEvent;
using population::TimeInForce;
using population::test::FakeTape;

namespace {

SnapshotEvent Ev(std::uint64_t seq, std::uint64_t ts_ns, std::vector<Level> bids,
                 std::vector<Level> asks) {
    SnapshotEvent e;
    e.seq = seq;
    e.ts_ns = ts_ns;
    e.symbol = "TEST";
    e.bids = std::move(bids);
    e.asks = std::move(asks);
    return e;
}

std::vector<SlotConfig> OneSlot() {
    return {SlotConfig{.slot_id = 1, .md_lag_ns = 0, .delta_ns = 1, .impact_lambda = 0.0}};
}

// Bids on the 0.01 grid, top tick first, no two prices shared.
std::vector<Level> BidLadder(long long top_ticks, int n, std::uint64_t qty) {
    std::vector<Level> levels;
    levels.reserve(static_cast<std::size_t>(n));
    for (int i = 0; i < n; ++i) {
        levels.push_back(Level{TicksToPrice(top_ticks - i, 0.01), qty});
    }
    return levels;
}

}  // namespace

TEST(PopulationTick, CountedEntryFiresOnEleventhSourceSnapshotIncludingRepeatedBbo) {
    for (const bool enabled : {false, true}) {
        std::vector<SnapshotEvent> events;
        for (std::uint64_t row = 1; row <= 12; ++row) {
            events.push_back(Ev(row, row * 100, {{100.0, 10}}, {{101.0, 5}}));
        }
        Population pop("C1", 0.01, std::make_unique<FakeTape>(std::move(events)), OneSlot());
        if (enabled) pop.SetSourceSnapshotKeyframes(true);
        pop.Start();
        unsigned updates = 0;
        std::uint64_t entry = 0;
        do {
            const auto& tick = pop.MakeTick();
            auto count = [&](const auto& book) {
                EXPECT_EQ(book.kind, BookPatchKind::Keyframe);
                if (++updates == 11) entry = tick.pop_ts_ns;
            };
            for (const auto& book : tick.books) count(book);
            const auto& slot = tick.slots[0];
            for (std::size_t i = 0; i < slot.n_books; ++i) count(slot.books[i]);
        } while (pop.Advance());
        EXPECT_EQ(updates, enabled ? 12u : 1u);
        EXPECT_EQ(entry, enabled ? 1100u : 0u);
    }
}

TEST(PopulationTick, SourceKeyframesDistinguishImpactAndRecoveryFromSnapshots) {
    auto tape = std::make_unique<FakeTape>(std::vector<SnapshotEvent>{
        Ev(1, 100, {{100.0, 10}}, {{101.0, 5}}),
        Ev(2, 400, {{100.0, 10}}, {{101.0, 5}}),
    });
    Population pop("C1", 0.01, std::move(tape),
                   {SlotConfig{.slot_id = 1, .delta_ns = 10, .impact_lambda = 1.0}});
    pop.SetStepNs(100);
    pop.SetSourceSnapshotKeyframes(true);
    pop.Start();
    const auto seed = pop.MakeTick();
    ASSERT_EQ(seed.books.size(), 1u);
    EXPECT_EQ(seed.books[0].kind, BookPatchKind::Keyframe);
    EXPECT_EQ(seed.books[0].source_ts_ns, 100u);
    EXPECT_EQ(seed.slots[0].n_books, 0u);

    OrderBatch batch;
    batch.orders.push_back(NewOrder{1, 1, "C1", Side::Buy, 101.0, 2, TimeInForce::Day});
    ASSERT_FALSE(pop.Submit(batch).HasFailure());
    ASSERT_TRUE(pop.Advance());
    const auto arrival = pop.MakeTick();
    EXPECT_EQ(arrival.pop_ts_ns, 110u);
    ASSERT_EQ(arrival.slots[0].trades.size(), 1u);
    ASSERT_EQ(arrival.slots[0].n_books, 1u);
    EXPECT_EQ(arrival.slots[0].books[0].kind, BookPatchKind::Diff);
    EXPECT_EQ(arrival.slots[0].books[0].source_ts_ns, 100u);
    ASSERT_EQ(arrival.slots[0].books[0].asks.size(), 1u);
    EXPECT_EQ(arrival.slots[0].books[0].asks[0].qty, 3u);

    ASSERT_TRUE(pop.Advance());
    const auto recovery = pop.MakeTick();
    EXPECT_EQ(recovery.pop_ts_ns, 200u);
    ASSERT_EQ(recovery.slots[0].n_books, 1u);
    EXPECT_EQ(recovery.slots[0].books[0].kind, BookPatchKind::Diff);
    EXPECT_EQ(recovery.slots[0].books[0].source_ts_ns, 100u);
    ASSERT_EQ(recovery.slots[0].books[0].asks.size(), 1u);
    EXPECT_EQ(recovery.slots[0].books[0].asks[0].qty, 5u);
    ASSERT_TRUE(pop.Advance());
    EXPECT_EQ(pop.MakeTick().slots[0].n_books, 0u);  // Quiet grid tick.
    ASSERT_TRUE(pop.Advance());
    const auto repeated = pop.MakeTick();
    EXPECT_EQ(repeated.pop_ts_ns, 400u);
    ASSERT_EQ(repeated.slots[0].n_books, 1u);
    EXPECT_EQ(repeated.slots[0].books[0].kind, BookPatchKind::Keyframe);
    EXPECT_EQ(repeated.slots[0].books[0].source_ts_ns, 400u);
    EXPECT_EQ(pop.MakeTick().slots[0].n_books, 0u);
}

TEST(PopulationTick, SourceKeyframesTrackEachLagAndComponentInJournal) {
    Population pop({SlotConfig{.slot_id = 1, .delta_ns = 1},
                    SlotConfig{.slot_id = 2, .md_lag_ns = 50, .delta_ns = 1}});
    pop.SetSourceSnapshotKeyframes(true);
    pop.Observe("C1", 0.01, Ev(1, 100, {{100.0, 10}}, {{101.0, 5}}));
    pop.StartAt(100);
    const auto first = pop.MakeTick();
    ASSERT_EQ(first.slots[0].n_books, 1u);
    EXPECT_EQ(first.slots[1].n_books, 0u);

    pop.Observe("C1", 0.01, Ev(2, 150, {{100.0, 10}}, {{101.0, 5}}));
    pop.AdvanceTo(150);
    const auto second = pop.MakeTick();
    for (const auto& slot : second.slots) {
        ASSERT_EQ(slot.n_books, 1u);
        EXPECT_EQ(slot.books[0].kind, BookPatchKind::Keyframe);
        EXPECT_EQ(slot.books[0].component_id, "C1");
    }

    pop.Observe("C2", 0.01, Ev(3, 200, {{200.0, 1}}, {{201.0, 2}}));
    pop.AdvanceTo(200);
    const auto third = pop.MakeTick();
    ASSERT_EQ(third.slots[0].n_books, 1u);
    EXPECT_EQ(third.slots[0].books[0].component_id, "C2");
    EXPECT_EQ(third.slots[0].books[0].source_ts_ns, 200u);
    ASSERT_EQ(third.slots[1].n_books, 1u);
    EXPECT_EQ(third.slots[1].books[0].component_id, "C1");
    EXPECT_EQ(third.slots[1].books[0].source_ts_ns, 150u);
    EXPECT_EQ(third.slots[1].books[0].kind, BookPatchKind::Keyframe);
}

TEST(PopulationTick, SourceKeyframesUseLatestVisibleSnapshotOnGrid) {
    auto tape = std::make_unique<FakeTape>(std::vector<SnapshotEvent>{
        Ev(1, 100, {{100.0, 10}}, {{101.0, 5}}),
        Ev(2, 120, {{100.0, 8}}, {{101.0, 5}}),
        Ev(3, 140, {{100.0, 7}}, {{101.0, 5}}),
        Ev(4, 180, {{100.0, 1}}, {{101.0, 5}}),
    });
    Population pop("C1", 0.01, std::move(tape),
                   {SlotConfig{.slot_id = 1, .md_lag_ns = 50, .delta_ns = 1}});
    pop.SetStepNs(100);
    pop.SetSourceSnapshotKeyframes(true);
    pop.Start();
    EXPECT_TRUE(pop.MakeTick().books.empty());
    ASSERT_TRUE(pop.Advance());
    const auto visible = pop.MakeTick();
    EXPECT_EQ(visible.pop_ts_ns, 200u);
    ASSERT_EQ(visible.books.size(), 1u);
    EXPECT_EQ(visible.books[0].kind, BookPatchKind::Keyframe);
    EXPECT_EQ(visible.books[0].source_ts_ns, 140u);
    ASSERT_EQ(visible.books[0].bids.size(), 1u);
    EXPECT_EQ(visible.books[0].bids[0].qty, 7u);  // 140 visible, 180 still hidden.
    EXPECT_FALSE(pop.Advance());  // No extra ticks to drain lagged books.
}

TEST(PopulationTick, LaggedBookKeepsItsSourceTimeAcrossOvernightJump) {
    constexpr std::uint64_t ms = 1'000'000;
    constexpr auto start = 1'000 * ms;
    constexpr auto open = start + 8 * 3'600'000 * ms;
    for (const bool keyframes : {false, true}) {
        SCOPED_TRACE(keyframes);
        auto tape = std::make_unique<FakeTape>(std::vector<SnapshotEvent>{
            Ev(1, start, {{100.0, 10}}, {{101.0, 5}}),
            Ev(2, start + 80 * ms, {{100.0, 8}}, {{101.0, 5}}),
            Ev(3, open, {{100.0, 6}}, {{101.0, 5}}),
            Ev(4, open + 100 * ms, {{100.0, 4}}, {{101.0, 5}}),
        });
        Population pop("C1", 0.01, std::move(tape),
                       {SlotConfig{.slot_id = 1, .md_lag_ns = 60 * ms, .delta_ns = 1}});
        pop.SetStepNs(100 * ms);
        pop.SetSourceSnapshotKeyframes(keyframes);
        pop.Start();
        const auto& hidden = pop.MakeTick();
        EXPECT_TRUE(hidden.books.empty());
        EXPECT_EQ(hidden.slots[0].n_books, 0u);

        ASSERT_TRUE(pop.Advance());
        const auto& seed = pop.MakeTick();
        EXPECT_EQ(seed.pop_ts_ns, start + 100 * ms);
        ASSERT_EQ(seed.books.size(), 1u);
        EXPECT_EQ(seed.books[0].source_ts_ns, start);

        const auto kind = keyframes ? BookPatchKind::Keyframe : BookPatchKind::Diff;
        ASSERT_TRUE(pop.Advance());
        const auto& overnight = pop.MakeTick();
        EXPECT_EQ(overnight.pop_ts_ns, open);
        ASSERT_EQ(overnight.slots[0].n_books, 1u);
        const auto& stale = overnight.slots[0].books[0];
        EXPECT_EQ(stale.kind, kind);
        EXPECT_EQ(stale.source_ts_ns, start + 80 * ms);
        ASSERT_EQ(stale.bids.size(), 1u);
        EXPECT_EQ(stale.bids[0].qty, 8u);

        ASSERT_TRUE(pop.Advance());
        const auto& next = pop.MakeTick();
        EXPECT_EQ(next.pop_ts_ns, open + 100 * ms);
        ASSERT_EQ(next.slots[0].n_books, 1u);
        const auto& fresh = next.slots[0].books[0];
        EXPECT_EQ(fresh.kind, kind);
        EXPECT_EQ(fresh.source_ts_ns, open);
        ASSERT_EQ(fresh.bids.size(), 1u);
        EXPECT_EQ(fresh.bids[0].qty, 6u);
        EXPECT_FALSE(pop.Advance());
    }
}

TEST(PopulationTick, LegacySharedSeedKeepsEachSlotsVisibleSourceTime) {
    Population pop({SlotConfig{.slot_id = 1, .md_lag_ns = 50, .delta_ns = 1},
                    SlotConfig{.slot_id = 2, .md_lag_ns = 80, .delta_ns = 1}});
    pop.SetSourceSnapshotKeyframes(true);
    pop.Observe("C1", 0.01, Ev(1, 100, {{100.0, 10}}, {{101.0, 5}}));
    pop.Observe("C1", 0.01, Ev(2, 140, {{100.0, 10}}, {{101.0, 5}}));
    pop.StartAt(200);
    const auto& seed = pop.MakeTick(false);
    ASSERT_EQ(seed.books.size(), 1u);
    for (const auto& slot : seed.slots) EXPECT_EQ(slot.n_books, 0u);

    pop.AdvanceTo(210);
    for (const auto& slot : pop.MakeTick(false).slots) EXPECT_EQ(slot.n_books, 0u);
    pop.AdvanceTo(220);
    const auto& next = pop.MakeTick(false);
    EXPECT_EQ(next.slots.at(0).n_books, 0u);
    ASSERT_EQ(next.slots.at(1).n_books, 1u);
    EXPECT_EQ(next.slots[1].books[0].source_ts_ns, 140u);
}

TEST(PopulationTick, EqualLevelsFromDifferentSourceTimesCannotSeedSharedBook) {
    Population pop({SlotConfig{.slot_id = 1, .md_lag_ns = 50, .delta_ns = 1, .impact_lambda = 1.0},
                    SlotConfig{.slot_id = 2, .md_lag_ns = 80, .delta_ns = 1, .impact_lambda = 1.0}});
    pop.Observe("C1", 0.01, Ev(1, 100, {{100.0, 10}}, {{101.0, 5}}));
    pop.Observe("C1", 0.01, Ev(2, 140, {{100.0, 10}}, {{101.0, 5}}));
    pop.StartAt(200);
    const auto& tick = pop.MakeTick();
    EXPECT_TRUE(tick.books.empty());
    for (const auto& slot : tick.slots) {
        ASSERT_EQ(slot.n_books, 1u);
        EXPECT_EQ(slot.books[0].kind, BookPatchKind::Keyframe);
    }
    EXPECT_EQ(tick.slots[0].books[0].source_ts_ns, 140u);
    EXPECT_EQ(tick.slots[1].books[0].source_ts_ns, 100u);
}

TEST(PopulationTick, LaggedSnapshotStaysInItsSourceSession) {
    constexpr std::uint64_t second = 1'000'000'000;
    const auto visible_ticks = [&](std::initializer_list<std::uint64_t> times) {
        std::vector<SnapshotEvent> events;
        for (const auto t : times) {
            events.push_back(Ev(events.size() + 1, t * second, {{100.0, 1}}, {{101.0, 1}}));
        }
        Population pop("C1", 0.01, std::make_unique<FakeTape>(std::move(events)),
                       {SlotConfig{.slot_id = 1, .md_lag_ns = 20 * second, .delta_ns = 1}});
        pop.SetSourceSnapshotKeyframes(true);
        pop.Start();
        std::vector<std::uint64_t> updates;
        do {
            const auto& tick = pop.MakeTick();
            if (!tick.books.empty() || tick.slots[0].n_books != 0) {
                updates.push_back(tick.pop_ts_ns / second);
            }
        } while (pop.Advance());
        return updates;
    };
    EXPECT_EQ(visible_ticks({100, 130, 150, 300}), (std::vector<std::uint64_t>{130, 150, 300}));
    EXPECT_EQ(visible_ticks({100, 130, 150}), (std::vector<std::uint64_t>{130, 150}));
    EXPECT_TRUE(visible_ticks({300}).empty());  // No pending 150s snapshot in a new session.
}

TEST(PopulationTick, LagHidesBookSoFirstTickIsNotShared) {
    auto tape = std::make_unique<FakeTape>(std::vector<SnapshotEvent>{
        Ev(1, 100, {{100.0, 10}}, {{101.0, 5}}),
        Ev(2, 200, {{100.0, 8}}, {{101.0, 5}}),
    });

    Population pop("C1", 0.01, std::move(tape),
                   {SlotConfig{.slot_id = 1, .md_lag_ns = 0, .delta_ns = 1},
                    SlotConfig{.slot_id = 2, .md_lag_ns = 100, .delta_ns = 1}});
    pop.Start();

    const auto tick = pop.MakeTick();
    EXPECT_EQ(tick.pop_ts_ns, 100u);
    // Slot 2 cannot see t-100 yet, so the first snap is not shared.
    EXPECT_TRUE(tick.books.empty());
    ASSERT_EQ(tick.slots.size(), 2u);
    ASSERT_EQ(tick.slots[0].n_books, 1u);
    EXPECT_EQ(tick.slots[0].books[0].kind, BookPatchKind::Keyframe);
    EXPECT_EQ(tick.slots[0].books[0].bids[0].qty, 10u);
    EXPECT_EQ(tick.slots[1].n_books, 0u);
}

TEST(PopulationTick, LaterTickSendsPerSlotDiff) {
    auto tape = std::make_unique<FakeTape>(std::vector<SnapshotEvent>{
        Ev(1, 100, {{100.0, 10}}, {{101.0, 5}}),
        Ev(2, 200, {{100.0, 8}}, {{101.0, 5}}),
    });

    Population pop("C1", 0.01, std::move(tape), OneSlot());
    pop.Start();
    (void)pop.MakeTick();

    ASSERT_TRUE(pop.Advance());
    const auto tick = pop.MakeTick();

    EXPECT_EQ(tick.pop_ts_ns, 200u);
    EXPECT_TRUE(tick.books.empty());
    ASSERT_EQ(tick.slots.size(), 1u);
    ASSERT_EQ(tick.slots[0].n_books, 1u);
    EXPECT_EQ(tick.slots[0].books[0].kind, BookPatchKind::Diff);
    ASSERT_EQ(tick.slots[0].books[0].bids.size(), 1u);
    EXPECT_DOUBLE_EQ(tick.slots[0].books[0].bids[0].price, 100.0);
    EXPECT_EQ(tick.slots[0].books[0].bids[0].qty, 8u);
}

TEST(PopulationTick, MdLagSlotsSeeDifferentBooks) {
    auto tape = std::make_unique<FakeTape>(std::vector<SnapshotEvent>{
        Ev(1, 100, {{100.0, 10}}, {{101.0, 5}}),
        Ev(2, 200, {{100.0, 8}}, {{101.0, 5}}),
        Ev(3, 300, {{100.0, 6}}, {{101.0, 5}}),
    });

    std::vector<SlotConfig> slots = {
        SlotConfig{.slot_id = 1, .md_lag_ns = 0, .delta_ns = 1},
        SlotConfig{.slot_id = 2, .md_lag_ns = 100, .delta_ns = 1},
    };
    Population pop("C1", 0.01, std::move(tape), std::move(slots));
    pop.Start();
    (void)pop.MakeTick();  // pop=100: slot2's view is before the tape

    ASSERT_TRUE(pop.Advance());  // pop=200
    {
        const auto tick = pop.MakeTick();
        ASSERT_EQ(tick.slots.size(), 2u);
        // slot1 view@200: qty 8 → Diff
        ASSERT_EQ(tick.slots[0].n_books, 1u);
        EXPECT_EQ(tick.slots[0].books[0].kind, BookPatchKind::Diff);
        EXPECT_EQ(tick.slots[0].books[0].bids[0].qty, 8u);
        // slot2 view@100: first book it is allowed to see
        ASSERT_EQ(tick.slots[1].n_books, 1u);
        EXPECT_EQ(tick.slots[1].books[0].kind, BookPatchKind::Keyframe);
        EXPECT_EQ(tick.slots[1].books[0].bids[0].qty, 10u);
    }

    ASSERT_TRUE(pop.Advance());  // pop=300
    {
        const auto tick = pop.MakeTick();
        ASSERT_EQ(tick.slots.size(), 2u);
        EXPECT_EQ(tick.slots[0].books[0].bids[0].qty, 6u);  // view@300
        ASSERT_EQ(tick.slots[1].n_books, 1u);
        EXPECT_EQ(tick.slots[1].books[0].kind, BookPatchKind::Diff);
        EXPECT_EQ(tick.slots[1].books[0].bids[0].qty, 8u);  // view@200
    }
}

// TZ §8.4 / IMPL 4.2: lagged view = old file snap − *current* eaten (not historical).
TEST(PopulationTick, MdLagAppliesCurrentImpactToOldFileSnap) {
    const double lambda = 1e-15;  // negligible recovery over 100ns
    auto tape = std::make_unique<FakeTape>(std::vector<SnapshotEvent>{
        Ev(1, 100, {{100.0, 10}}, {{101.0, 10}}),
        Ev(2, 200, {{100.0, 10}}, {{101.0, 10}}),
    });

    Population pop("C1", 0.01, std::move(tape),
                   {SlotConfig{.slot_id = 1, .md_lag_ns = 100, .delta_ns = 1,
                               .impact_lambda = lambda}});
    pop.Start();
    EXPECT_EQ(pop.MakeTick().slots[0].n_books, 0u);  // pop=100, lag hides the book

    OrderBatch batch;
    batch.orders.push_back(NewOrder{
        .slot_id = 1,
        .client_order_id = 1,
        .component_id = "C1",
        .side = Side::Buy,
        .price = 101.0,
        .qty = 4,
        .tif = TimeInForce::Day,
    });
    EXPECT_EQ(pop.Submit(batch).order_results[0], OrderResult::Ok);

    ASSERT_TRUE(pop.Advance());  // pop=101: fill arrives before the lagged book
    const auto arrival = pop.MakeTick();
    EXPECT_EQ(arrival.pop_ts_ns, 101u);
    ASSERT_EQ(arrival.slots[0].trades.size(), 1u);
    EXPECT_EQ(arrival.slots[0].trades[0].qty, 4u);
    EXPECT_EQ(arrival.slots[0].n_books, 0u);
    ASSERT_TRUE(pop.Advance());  // pop=200: lagged book is now visible
    const auto tick = pop.MakeTick();
    // First visible book, and the only slot sees it: shared keyframe.
    // view_ts=100: file ask still 10, current eaten 4 → effective 6
    ASSERT_EQ(tick.books.size(), 1u);
    EXPECT_EQ(tick.books[0].kind, BookPatchKind::Keyframe);
    ASSERT_FALSE(tick.books[0].asks.empty());
    EXPECT_DOUBLE_EQ(tick.books[0].asks[0].price, 101.0);
    EXPECT_EQ(tick.books[0].asks[0].qty, 6u);
    EXPECT_EQ(tick.slots[0].n_books, 0u);
}

TEST(PopulationTick, FixedStepHoldsBookUntilDatasetEvent) {
    auto tape = std::make_unique<FakeTape>(std::vector<SnapshotEvent>{
        Ev(1, 100, {{100.0, 10}}, {{101.0, 5}}),
        Ev(2, 1000, {{100.0, 8}}, {{101.0, 5}}),
    });
    Population pop("C1", 0.01, std::move(tape), OneSlot());
    pop.SetStepNs(300);
    pop.Start();
    (void)pop.MakeTick();

    ASSERT_TRUE(pop.Advance());
    EXPECT_EQ(pop.clock().pop_ts_ns(), 400u);
    EXPECT_EQ(pop.MakeTick().slots[0].n_books, 0u);

    ASSERT_TRUE(pop.Advance());
    EXPECT_EQ(pop.clock().pop_ts_ns(), 700u);
    EXPECT_EQ(pop.MakeTick().slots[0].n_books, 0u);

    ASSERT_TRUE(pop.Advance());
    EXPECT_EQ(pop.clock().pop_ts_ns(), 1000u);
    const auto tick = pop.MakeTick();
    ASSERT_EQ(tick.slots[0].n_books, 1u);
    EXPECT_EQ(tick.slots[0].books[0].kind, BookPatchKind::Diff);
    EXPECT_EQ(tick.slots[0].books[0].bids[0].qty, 8u);

    EXPECT_FALSE(pop.Advance());
}

TEST(PopulationTick, GapLongerThanThresholdJumpsToNextEvent) {
    constexpr std::uint64_t kOpen = 100 + kSessionGapNs + 1;
    auto tape = std::make_unique<FakeTape>(std::vector<SnapshotEvent>{
        Ev(1, 100, {{100.0, 10}}, {{101.0, 5}}),
        Ev(2, kOpen, {{100.0, 8}}, {{101.0, 5}}),
    });
    Population pop("C1", 0.01, std::move(tape), OneSlot());
    pop.SetStepNs(100);
    pop.Start();
    (void)pop.MakeTick();

    ASSERT_TRUE(pop.Advance());
    EXPECT_EQ(pop.clock().pop_ts_ns(), kOpen);
    const auto tick = pop.MakeTick();
    ASSERT_EQ(tick.slots[0].n_books, 1u);
    EXPECT_EQ(tick.slots[0].books[0].bids[0].qty, 8u);
    EXPECT_FALSE(pop.Advance());
}

TEST(PopulationTick, GapShorterThanThresholdKeepsTheStep) {
    auto tape = std::make_unique<FakeTape>(std::vector<SnapshotEvent>{
        Ev(1, 100, {{100.0, 10}}, {{101.0, 5}}),
        Ev(2, 500, {{100.0, 8}}, {{101.0, 5}}),
    });
    Population pop("C1", 0.01, std::move(tape), OneSlot());
    pop.SetStepNs(100);
    pop.Start();
    (void)pop.MakeTick();

    ASSERT_TRUE(pop.Advance());
    EXPECT_EQ(pop.clock().pop_ts_ns(), 200u);
    EXPECT_EQ(pop.MakeTick().slots[0].n_books, 0u);
}

TEST(PopulationTick, OrderDueInsideAGapFillsAtArrival) {
    constexpr std::uint64_t kOpen = 100 + kSessionGapNs + 1;
    auto tape = std::make_unique<FakeTape>(std::vector<SnapshotEvent>{
        Ev(1, 100, {{100.0, 10}}, {{101.0, 5}}),
        Ev(2, kOpen, {{100.0, 10}}, {{101.0, 5}}),
    });
    Population pop("C1", 0.01, std::move(tape),
                   {SlotConfig{.slot_id = 1, .md_lag_ns = 0, .delta_ns = 50, .impact_lambda = 0.0}});
    pop.SetStepNs(100);
    pop.Start();

    OrderBatch batch;
    batch.orders.push_back(NewOrder{
        .slot_id = 1,
        .client_order_id = 7,
        .component_id = "C1",
        .side = Side::Buy,
        .price = 101.0,
        .qty = 1,
        .tif = TimeInForce::Day,
    });
    EXPECT_EQ(pop.Submit(batch).order_results[0], OrderResult::Ok);

    ASSERT_TRUE(pop.Advance());
    EXPECT_EQ(pop.clock().pop_ts_ns(), 150u);
    const auto tick = pop.MakeTick();
    ASSERT_EQ(tick.slots[0].trades.size(), 1u);
    EXPECT_EQ(tick.slots[0].trades[0].exec_type, ExecType::Fill);
    EXPECT_EQ(tick.slots[0].trades[0].qty, 1u);
    EXPECT_DOUBLE_EQ(tick.slots[0].trades[0].price, 101.0);
}

TEST(PopulationTick, NegativeStepFollowsDatasetTimestamps) {
    auto tape = std::make_unique<FakeTape>(std::vector<SnapshotEvent>{
        Ev(1, 100, {{100.0, 10}}, {{101.0, 5}}),
        Ev(2, 1000, {{100.0, 8}}, {{101.0, 5}}),
    });
    Population pop("C1", 0.01, std::move(tape), OneSlot());
    pop.SetStepNs(-1);
    pop.Start();
    ASSERT_TRUE(pop.Advance());
    EXPECT_EQ(pop.clock().pop_ts_ns(), 1000u);
}

TEST(PopulationTick, LongDiffBecomesKeyframeOfFullBook) {
    // 40 bids shifted completely: 40 new prices + 40 deletions = 80 diff rows.
    constexpr long long kTop = 10'000;  // price 100.00
    constexpr int kDepth = 40;
    const std::vector<Level> asks = {{101.0, 5}};
    auto tape = std::make_unique<FakeTape>(std::vector<SnapshotEvent>{
        Ev(1, 100, BidLadder(kTop, kDepth, 10), asks),
        Ev(2, 200, BidLadder(kTop - kDepth, kDepth, 10), asks),
        Ev(3, 300, BidLadder(kTop - kDepth, kDepth, 10), asks),
    });

    Population pop("C1", 0.01, std::move(tape), OneSlot());
    pop.Start();
    (void)pop.MakeTick();

    ASSERT_TRUE(pop.Advance());
    {
        const auto tick = pop.MakeTick();
        ASSERT_EQ(tick.slots.size(), 1u);
        ASSERT_EQ(tick.slots[0].n_books, 1u);
        const auto& book = tick.slots[0].books[0];
        EXPECT_EQ(book.kind, BookPatchKind::Keyframe);
        ASSERT_EQ(book.bids.size(), static_cast<std::size_t>(kDepth));
        EXPECT_DOUBLE_EQ(book.bids.front().price, TicksToPrice(kTop - kDepth, 0.01));
        EXPECT_DOUBLE_EQ(book.bids.back().price, TicksToPrice(kTop - 2 * kDepth + 1, 0.01));
        EXPECT_EQ(book.bids.front().qty, 10u);
        ASSERT_EQ(book.asks.size(), 1u);
        EXPECT_DOUBLE_EQ(book.asks[0].price, 101.0);
        EXPECT_EQ(book.asks[0].qty, 5u);
    }

    ASSERT_TRUE(pop.Advance());
    {
        const auto tick = pop.MakeTick();
        ASSERT_EQ(tick.slots.size(), 1u);
        EXPECT_EQ(tick.slots[0].n_books, 0u);
    }
}

TEST(PopulationTick, QuietTickKeepsPatchBuffers) {
    auto tape = std::make_unique<FakeTape>(std::vector<SnapshotEvent>{
        Ev(1, 100, {{100.0, 10}}, {{101.0, 5}}),
        Ev(2, 200, {{100.0, 10}}, {{101.0, 5}}),
        Ev(3, 300, {{100.0, 8}}, {{101.0, 5}}),
        Ev(4, 400, {{100.0, 8}}, {{101.0, 5}}),
        Ev(5, 500, {{100.0, 7}}, {{101.0, 5}}),
    });
    Population pop("C1", 0.01, std::move(tape), OneSlot());
    pop.Start();
    (void)pop.MakeTick();

    ASSERT_TRUE(pop.Advance());
    EXPECT_EQ(pop.MakeTick().slots[0].n_books, 0u);

    ASSERT_TRUE(pop.Advance());
    const population::TickView& born = pop.MakeTick();
    ASSERT_EQ(born.slots[0].n_books, 1u);
    const std::size_t stored = born.slots[0].books.size();
    const std::size_t bid_cap = born.slots[0].books[0].bids.capacity();
    const std::size_t ask_cap = born.slots[0].books[0].asks.capacity();
    EXPECT_GE(bid_cap, population::kMaxDiffLevelsPerSide);
    EXPECT_GE(ask_cap, population::kMaxDiffLevelsPerSide);

    ASSERT_TRUE(pop.Advance());
    const population::TickView& quiet = pop.MakeTick();
    EXPECT_EQ(quiet.slots[0].n_books, 0u);
    EXPECT_EQ(quiet.slots[0].books.size(), stored);
    EXPECT_EQ(quiet.slots[0].books[0].bids.capacity(), bid_cap);
    EXPECT_EQ(quiet.slots[0].books[0].asks.capacity(), ask_cap);

    ASSERT_TRUE(pop.Advance());
    const population::TickView& again = pop.MakeTick();
    ASSERT_EQ(again.slots[0].n_books, 1u);
    EXPECT_EQ(again.slots[0].books.size(), stored);
    EXPECT_EQ(again.slots[0].books[0].bids.capacity(), bid_cap);
    EXPECT_EQ(again.slots[0].books[0].asks.capacity(), ask_cap);
    EXPECT_EQ(again.slots[0].books[0].kind, BookPatchKind::Diff);
    EXPECT_EQ(again.slots[0].books[0].bids[0].qty, 7u);
}
