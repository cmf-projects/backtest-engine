#include "dataset/make_tape.hpp"
#include "transport/bus_framing.hpp"
#include "transport/bus_messages.hpp"
#include "transport/population_session.hpp"
#include "transport/queue_registry.hpp"
#include "transport/spsc_bus.hpp"
#include "transport/uds_control.hpp"

#include "fake_tape.hpp"

#include <gtest/gtest.h>

#include <algorithm>
#include <atomic>
#include <chrono>
#include <memory>
#include <optional>
#include <string>
#include <thread>
#include <tuple>
#include <unistd.h>
#include <vector>

using population::Level;
using population::SnapshotEvent;
using population::test::FakeTape;
using transport::AckStatus;
using transport::BusAssetRole;
using transport::BusComponent;
using transport::BusMsgType;
using transport::BusOpen;
using transport::BusOpenAck;
using transport::BusOrder;
using transport::BusOrderBatch;
using transport::BusOrdersAck;
using transport::BusPrice;
using transport::BusSide;
using transport::BusSlotConfig;
using transport::BusTick;
using transport::BusTimeInForce;
using transport::CreateQueues;
using transport::DecodeBusEnd;
using transport::DecodeBusError;
using transport::DecodeBusOpenAck;
using transport::DecodeBusOrdersAck;
using transport::DecodeBusTick;
using transport::EncodeBusAdvance;
using transport::EncodeBusClose;
using transport::EncodeBusOpen;
using transport::EncodeBusOrderBatch;
using transport::ErrorCode;
using transport::FinishSessionStatus;
using transport::PopulationSession;
using transport::QueueRegistry;
using transport::RequestCreateQueues;
using transport::ServeCreateQueues;
using transport::SessionConfig;
using transport::SessionEnded;
using transport::SessionEndStatus;
using transport::SpscBus;
using transport::UdsConn;
using transport::UdsConnect;
using transport::UdsListener;
using transport::WaitSessionEnded;
using transport::BusRecvResult;

namespace {

std::string TempSockPath() {
    return "/tmp/cmf-uds-session-" +
           std::to_string(
               std::chrono::steady_clock::now().time_since_epoch().count()) +
           "-" + std::to_string(::getpid()) + ".sock";
}

bool RecvMessage(SpscBus& bus, BusMsgType& type, std::vector<std::uint8_t>& payload,
                 std::chrono::milliseconds timeout = std::chrono::milliseconds(2000)) {
    const auto deadline = std::chrono::steady_clock::now() + timeout;
    while (std::chrono::steady_clock::now() < deadline) {
        const auto r = bus.TryRecv(type, payload);
        if (r == BusRecvResult::Message) {
            return true;
        }
        if (r == BusRecvResult::ProtocolError) {
            return false;
        }
        std::this_thread::sleep_for(std::chrono::milliseconds(1));
    }
    return false;
}

SnapshotEvent Ev(std::uint64_t seq, std::uint64_t ts_ns, std::vector<Level> bids,
                 std::vector<Level> asks) {
    SnapshotEvent e;
    e.seq = seq;
    e.ts_ns = ts_ns;
    e.symbol = "SBER";
    e.bids = std::move(bids);
    e.asks = std::move(asks);
    return e;
}

BusOpen MakeTestOpen(std::string population_id, std::uint32_t n_slots) {
    BusOpen open;
    open.population_id = std::move(population_id);
    open.components.push_back(BusComponent{
        .component_id = "SPOT",
        .role = BusAssetRole::Spot,
        .dataset_path = "/tmp/stub.jsonl",
        .class_code = "TQBR",
        .sec_code = "SBER",
        .tick_size = "0.01",
    });
    for (std::uint32_t i = 0; i < n_slots; ++i) {
        open.slots.push_back(BusSlotConfig{
            .slot_id = i + 1,
            .md_lag_ns = 0,
            .delta_ns = 1,
            .impact_lambda = "1e-15",
        });
    }
    return open;
}

SessionConfig MakeCfg(std::string population_id, std::vector<SnapshotEvent> events) {
    SessionConfig cfg;
    cfg.population_id = std::move(population_id);
    cfg.drain_timeout_ms = 2'000;
    cfg.make_tape = [events = std::move(events)](const BusComponent&) mutable {
        return std::make_unique<FakeTape>(std::move(events));
    };
    return cfg;
}

void ExpectOpenRejected(const std::string& population_id, BusOpen open,
                        const std::string& message_part, std::optional<std::uint64_t> first_ts = 1) {
    const std::string path = TempSockPath();
    auto listener = UdsListener::Bind(path);
    QueueRegistry registry;

    FinishSessionStatus status = FinishSessionStatus::Failed;
    SessionEnded ended;
    BusOpenAck open_ack;

    std::thread server([&] {
        const int raw = listener.AcceptTimeout(5000);
        if (raw < 0) {
            return;
        }
        UdsConn conn(raw);
        if (ServeCreateQueues(conn, registry).status != AckStatus::Ok) {
            return;
        }
        SessionConfig cfg;
        cfg.population_id = population_id;
        if (first_ts) cfg = MakeCfg(population_id, {Ev(1, *first_ts, {{1.0, 1}}, {{2.0, 1}})});
        PopulationSession session(conn, registry, std::move(cfg));
        status = session.Run();
    });

    std::thread client([&] {
        const int raw = UdsConnect(path);
        if (raw < 0) {
            return;
        }
        UdsConn conn(raw);
        const auto ack = RequestCreateQueues(conn, CreateQueues{.population_id = population_id});
        if (ack.status != AckStatus::Ok) {
            return;
        }

        SpscBus out(registry.FindOut(ack.out_queue));
        SpscBus in(registry.FindIn(ack.in_queue));
        if (!in.TrySend(BusMsgType::Open, EncodeBusOpen(open))) {
            return;
        }

        BusMsgType type{};
        std::vector<std::uint8_t> payload;
        ASSERT_TRUE(RecvMessage(out, type, payload));
        EXPECT_EQ(type, BusMsgType::OpenAck);
        ASSERT_TRUE(DecodeBusOpenAck(payload.data(), payload.size(), open_ack));
        EXPECT_EQ(open_ack.status, AckStatus::Error);
        if (open_ack.status != AckStatus::Error) {
            (void)in.TrySend(BusMsgType::Close, EncodeBusClose());
            return;
        }
        EXPECT_FALSE(open_ack.message.empty());

        while (RecvMessage(out, type, payload, std::chrono::milliseconds(50))) {
            if (type == BusMsgType::Error) {
                break;
            }
        }

        ASSERT_TRUE(WaitSessionEnded(conn, ended));
        EXPECT_FALSE(ended.message.empty());
        (void)in.TrySend(BusMsgType::Close, EncodeBusClose());
    });

    server.join();
    client.join();

    EXPECT_EQ(status, FinishSessionStatus::ClosedByClient);
    EXPECT_EQ(ended.status, SessionEndStatus::Fatal);
    EXPECT_EQ(open_ack.status, AckStatus::Error);
    if (!message_part.empty()) {
        EXPECT_NE(open_ack.message.find(message_part), std::string::npos);
    }
    EXPECT_EQ(registry.size(), 0u);
}

}  // namespace

TEST(PopulationSession, UnsupportedTickSizeIsFatal) {
    for (const char* tick_size : {"5", "0.3"}) {
        const std::string id = std::string("pop-tick-") + (tick_size[0] == '5' ? "5" : "03");
        BusOpen open = MakeTestOpen(id, 1);
        open.components[0].tick_size = tick_size;
        ExpectOpenRejected(id, std::move(open), "tick_size");
    }
}

TEST(PopulationSession, BadImpactLambdaIsFatal) {
    for (const char* lambda : {"abc", "-1", "0"}) {
        const char* tag = "zero";
        if (lambda[0] == 'a') {
            tag = "abc";
        } else if (lambda[0] == '-') {
            tag = "neg";
        }
        const std::string id = std::string("pop-lam-") + tag;
        BusOpen open = MakeTestOpen(id, 1);
        open.slots[0].impact_lambda = lambda;
        ExpectOpenRejected(id, std::move(open), "impact_lambda");
    }
}

TEST(PopulationSession, BadStepNsIsFatal) {
    BusOpen open = MakeTestOpen("pop-step", 1);
    open.step_ns = 0;
    ExpectOpenRejected("pop-step", std::move(open), "step_ns");
}

static void CheckPopulationReplay(bool source_keyframes, bool timestamps = false) {
    const std::string path = TempSockPath();
    auto listener = UdsListener::Bind(path);
    QueueRegistry registry;

    FinishSessionStatus status = FinishSessionStatus::Failed;
    SessionEnded ended;

    auto events = std::vector<SnapshotEvent>{
        Ev(1, 100, {{100.0, 10}}, {{101.0, 5}}),
        Ev(2, 150, {{100.0, 10}}, {{101.0, 5}}),
        Ev(3, 200, {{100.0, 8}}, {{101.0, 5}}),
    };

    std::thread server([&] {
        const int raw = listener.AcceptTimeout(5000);
        if (raw < 0) {
            return;
        }
        UdsConn conn(raw);
        if (ServeCreateQueues(conn, registry).status != AckStatus::Ok) {
            return;
        }
        auto cfg = MakeCfg("pop-n", std::move(events));
        cfg.source_snapshot_keyframes = source_keyframes;
        PopulationSession session(conn, registry, std::move(cfg));
        status = session.Run();
    });

    std::thread client([&] {
        const int raw = UdsConnect(path);
        if (raw < 0) {
            return;
        }
        UdsConn conn(raw);
        const auto ack = RequestCreateQueues(conn, CreateQueues{.population_id = "pop-n",
                                                               .source_timestamps = timestamps});
        EXPECT_EQ(ack.message, timestamps ? transport::kSourceTimestamps : transport::kSlotObservations);
        if (ack.status != AckStatus::Ok) {
            return;
        }

        SpscBus out(registry.FindOut(ack.out_queue));
        SpscBus in(registry.FindIn(ack.in_queue));

        auto open = MakeTestOpen("pop-n", 1);
        open.slot_observations = timestamps;
        if (!in.TrySend(BusMsgType::Open, EncodeBusOpen(open))) {
            return;
        }

        BusMsgType type{};
        std::vector<std::uint8_t> payload;
        if (!RecvMessage(out, type, payload) || type != BusMsgType::OpenAck) {
            return;
        }
        BusOpenAck open_ack;
        if (!DecodeBusOpenAck(payload.data(), payload.size(), open_ack) ||
            open_ack.status != AckStatus::Ok || open_ack.n_slots != 1u) {
            return;
        }

        EXPECT_EQ(open_ack.message, source_keyframes ? "source_snapshot_keyframes=true" : "");
        if (!RecvMessage(out, type, payload) || type != BusMsgType::Tick) {
            return;
        }
        BusTick tick;
        if (!DecodeBusTick(payload.data(), payload.size(), tick) || tick.pop_ts_ns != 100u ||
            tick.slots.size() != 1u || tick.n_books != 1u || tick.books.empty() ||
            tick.slots[0].n_books != 0u) {
            return;
        }
        EXPECT_EQ(tick.books[0].component_id, "SPOT");
        EXPECT_FALSE(tick.books[0].bids.empty());
        EXPECT_EQ(tick.books[0].source_ts_ns, timestamps ? std::optional{100u} : std::nullopt);

        // Only the opt-in mode sends a book for an unchanged snapshot.
        ASSERT_TRUE(in.TrySend(BusMsgType::Advance, EncodeBusAdvance()));
        ASSERT_TRUE(RecvMessage(out, type, payload));
        ASSERT_EQ(type, BusMsgType::Tick);
        ASSERT_TRUE(DecodeBusTick(payload.data(), payload.size(), tick));
        EXPECT_EQ(tick.pop_ts_ns, 150u);
        EXPECT_EQ(tick.n_books, 0u);
        ASSERT_EQ(tick.slots[0].n_books, source_keyframes ? 1u : 0u);
        if (source_keyframes) {
            const auto& book = tick.slots[0].books[0];
            EXPECT_EQ(book.kind, transport::BusBookPatchKind::Keyframe);
            EXPECT_EQ(book.component_id, "SPOT");
            ASSERT_EQ(book.bids.size(), 1u);
            EXPECT_EQ(book.bids[0].qty, 10u);
        }

        // A changed snapshot carries the same marker in source mode.
        if (!in.TrySend(BusMsgType::Advance, EncodeBusAdvance())) {
            return;
        }
        if (!RecvMessage(out, type, payload) || type != BusMsgType::Tick) {
            return;
        }
        if (!DecodeBusTick(payload.data(), payload.size(), tick) || tick.pop_ts_ns != 200u) {
            return;
        }
        ASSERT_EQ(tick.slots[0].n_books, 1u);
        EXPECT_EQ(tick.slots[0].books[0].source_ts_ns, timestamps ? std::optional{200u} : std::nullopt);
        EXPECT_EQ(tick.slots[0].books[0].kind, source_keyframes
            ? transport::BusBookPatchKind::Keyframe : transport::BusBookPatchKind::Diff);

        // Advance past EOF → End.
        if (!in.TrySend(BusMsgType::Advance, EncodeBusAdvance())) {
            return;
        }
        if (!RecvMessage(out, type, payload) || type != BusMsgType::End ||
            !DecodeBusEnd(payload.data(), payload.size())) {
            return;
        }

        if (!WaitSessionEnded(conn, ended)) {
            return;
        }
        (void)in.TrySend(BusMsgType::Close, EncodeBusClose());
    });

    server.join();
    client.join();

    EXPECT_EQ(status, FinishSessionStatus::ClosedByClient);
    EXPECT_EQ(ended.status, SessionEndStatus::Ok);
    EXPECT_EQ(registry.size(), 0u);
}

TEST(PopulationSession, OpenTickAdvanceEndWithPopulation) {
    CheckPopulationReplay(false);
}

TEST(PopulationSession, SourceKeyframesIncludeRepeatedSnapshotsOnWire) {
    CheckPopulationReplay(true);
}

TEST(PopulationSession, NegotiatesSourceTimesForSharedAndSlotBooks) {
    CheckPopulationReplay(false, true);
    CheckPopulationReplay(true, true);
}

TEST(PopulationSession, SubmitOrderThenAdvance) {
    const std::string path = TempSockPath();
    auto listener = UdsListener::Bind(path);
    QueueRegistry registry;

    FinishSessionStatus status = FinishSessionStatus::Failed;
    SessionEnded ended;

    auto events = std::vector<SnapshotEvent>{
        Ev(1, 100, {{100.0, 10}}, {{101.0, 5}}),
        Ev(2, 200, {{100.0, 10}}, {{101.0, 5}}),
    };

    std::thread server([&] {
        const int raw = listener.AcceptTimeout(5000);
        if (raw < 0) {
            return;
        }
        UdsConn conn(raw);
        if (ServeCreateQueues(conn, registry).status != AckStatus::Ok) {
            return;
        }
        PopulationSession session(conn, registry, MakeCfg("pop-o", std::move(events)));
        status = session.Run();
    });

    std::thread client([&] {
        const int raw = UdsConnect(path);
        if (raw < 0) {
            return;
        }
        UdsConn conn(raw);
        const auto ack = RequestCreateQueues(conn, CreateQueues{.population_id = "pop-o"});
        if (ack.status != AckStatus::Ok) {
            return;
        }

        SpscBus out(registry.FindOut(ack.out_queue));
        SpscBus in(registry.FindIn(ack.in_queue));

        if (!in.TrySend(BusMsgType::Open, EncodeBusOpen(MakeTestOpen("pop-o", 1)))) {
            return;
        }

        BusMsgType type{};
        std::vector<std::uint8_t> payload;
        if (!RecvMessage(out, type, payload) || type != BusMsgType::OpenAck) {
            return;
        }
        if (!RecvMessage(out, type, payload) || type != BusMsgType::Tick) {
            return;
        }

        BusOrderBatch batch;
        batch.orders.push_back(BusOrder{
            .slot_id = 1,
            .client_order_id = 7,
            .component_id = "SPOT",
            .side = BusSide::Buy,
            .price = BusPrice{.whole = 101, .frac = 0},
            .qty = 1,
            .tif = BusTimeInForce::Day,
        });
        if (!in.TrySend(BusMsgType::OrderBatch, EncodeBusOrderBatch(batch))) {
            return;
        }
        if (!RecvMessage(out, type, payload) || type != BusMsgType::OrdersAck) {
            return;
        }
        BusOrdersAck orders_ack;
        if (!DecodeBusOrdersAck(payload.data(), payload.size(), orders_ack) ||
            orders_ack.status != AckStatus::Ok) {
            return;
        }

        if (!in.TrySend(BusMsgType::Advance, EncodeBusAdvance())) {
            return;
        }
        if (!RecvMessage(out, type, payload) || type != BusMsgType::Tick) {
            return;
        }

        BusTick arrival;
        ASSERT_TRUE(DecodeBusTick(payload.data(), payload.size(), arrival));
        EXPECT_EQ(arrival.pop_ts_ns, 101u);
        ASSERT_EQ(arrival.slots[0].trades.size(), 1u);
        EXPECT_EQ(arrival.slots[0].trades[0].qty, 1u);

        ASSERT_TRUE(in.TrySend(BusMsgType::Advance, EncodeBusAdvance()));
        ASSERT_TRUE(RecvMessage(out, type, payload));
        ASSERT_EQ(type, BusMsgType::Tick);
        BusTick market;
        ASSERT_TRUE(DecodeBusTick(payload.data(), payload.size(), market));
        EXPECT_EQ(market.pop_ts_ns, 200u);

        if (!in.TrySend(BusMsgType::Advance, EncodeBusAdvance())) {
            return;
        }
        if (!RecvMessage(out, type, payload) || type != BusMsgType::End) {
            return;
        }

        if (!WaitSessionEnded(conn, ended)) {
            return;
        }
        (void)in.TrySend(BusMsgType::Close, EncodeBusClose());
    });

    server.join();
    client.join();

    EXPECT_EQ(status, FinishSessionStatus::ClosedByClient);
    EXPECT_EQ(ended.status, SessionEndStatus::Ok);
    EXPECT_EQ(registry.size(), 0u);
}

TEST(PopulationSession, ClientCloseAfterTick) {
    const std::string path = TempSockPath();
    auto listener = UdsListener::Bind(path);
    QueueRegistry registry;

    FinishSessionStatus status = FinishSessionStatus::Failed;
    SessionEnded ended;

    auto events = std::vector<SnapshotEvent>{
        Ev(1, 100, {{100.0, 10}}, {{101.0, 5}}),
        Ev(2, 200, {{100.0, 8}}, {{101.0, 5}}),
    };

    std::thread server([&] {
        const int raw = listener.AcceptTimeout(5000);
        if (raw < 0) {
            return;
        }
        UdsConn conn(raw);
        if (ServeCreateQueues(conn, registry).status != AckStatus::Ok) {
            return;
        }
        PopulationSession session(conn, registry, MakeCfg("pop-c", std::move(events)));
        status = session.Run();
    });

    std::thread client([&] {
        const int raw = UdsConnect(path);
        if (raw < 0) {
            return;
        }
        UdsConn conn(raw);
        const auto ack = RequestCreateQueues(conn, CreateQueues{.population_id = "pop-c"});
        if (ack.status != AckStatus::Ok) {
            return;
        }

        SpscBus out(registry.FindOut(ack.out_queue));
        SpscBus in(registry.FindIn(ack.in_queue));

        if (!in.TrySend(BusMsgType::Open, EncodeBusOpen(MakeTestOpen("pop-c", 1)))) {
            return;
        }

        BusMsgType type{};
        std::vector<std::uint8_t> payload;
        if (!RecvMessage(out, type, payload) || type != BusMsgType::OpenAck) {
            return;
        }
        if (!RecvMessage(out, type, payload) || type != BusMsgType::Tick) {
            return;
        }

        if (!in.TrySend(BusMsgType::Close, EncodeBusClose())) {
            return;
        }
        (void)WaitSessionEnded(conn, ended);
    });

    server.join();
    client.join();

    EXPECT_EQ(status, FinishSessionStatus::ClosedByClient);
    EXPECT_EQ(ended.status, SessionEndStatus::Ok);
    EXPECT_EQ(ended.reason_code, ErrorCode::ClientClose);
    EXPECT_EQ(registry.size(), 0u);
}

TEST(PopulationSession, ShutdownFlagFinishesSession) {
    const std::string path = TempSockPath();
    auto listener = UdsListener::Bind(path);
    QueueRegistry registry;

    FinishSessionStatus status = FinishSessionStatus::Failed;
    SessionEnded ended;
    std::atomic<bool> shutdown{false};

    auto events = std::vector<SnapshotEvent>{
        Ev(1, 100, {{100.0, 10}}, {{101.0, 5}}),
        Ev(2, 200, {{100.0, 8}}, {{101.0, 5}}),
    };

    std::thread server([&] {
        const int raw = listener.AcceptTimeout(5000);
        if (raw < 0) {
            return;
        }
        UdsConn conn(raw);
        if (ServeCreateQueues(conn, registry).status != AckStatus::Ok) {
            return;
        }
        SessionConfig cfg = MakeCfg("pop-stop", std::move(events));
        cfg.shutdown = &shutdown;
        PopulationSession session(conn, registry, std::move(cfg));
        status = session.Run();
    });

    std::thread client([&] {
        const int raw = UdsConnect(path);
        if (raw < 0) {
            return;
        }
        UdsConn conn(raw);
        const auto ack = RequestCreateQueues(conn, CreateQueues{.population_id = "pop-stop"});
        if (ack.status != AckStatus::Ok) {
            return;
        }

        SpscBus out(registry.FindOut(ack.out_queue));
        SpscBus in(registry.FindIn(ack.in_queue));

        if (!in.TrySend(BusMsgType::Open, EncodeBusOpen(MakeTestOpen("pop-stop", 1)))) {
            return;
        }

        BusMsgType type{};
        std::vector<std::uint8_t> payload;
        if (!RecvMessage(out, type, payload) || type != BusMsgType::OpenAck) {
            return;
        }
        if (!RecvMessage(out, type, payload) || type != BusMsgType::Tick) {
            return;
        }

        // Venue stop while awaiting Order/Advance — should FinishFatal quickly.
        shutdown.store(true);
        if (auto* q = registry.FindIn(ack.in_queue)) {
            q->Notify();
        }
        if (auto* q = registry.FindOut(ack.out_queue)) {
            q->Notify();
        }
        if (!WaitSessionEnded(conn, ended)) {
            return;
        }
        (void)in.TrySend(BusMsgType::Close, EncodeBusClose());
    });

    server.join();
    client.join();

    EXPECT_EQ(status, FinishSessionStatus::ClosedByClient);
    EXPECT_EQ(ended.status, SessionEndStatus::Fatal);
    EXPECT_EQ(ended.reason_code, ErrorCode::Internal);
    EXPECT_EQ(ended.message, "venue shutdown");
    EXPECT_EQ(registry.size(), 0u);
}

TEST(PopulationSession, ConnStopFinishesWithoutDrain) {
    const std::string path = TempSockPath();
    auto listener = UdsListener::Bind(path);
    QueueRegistry registry;

    FinishSessionStatus status = FinishSessionStatus::Failed;
    SessionEnded ended;
    std::atomic<bool> conn_stop{false};

    auto events = std::vector<SnapshotEvent>{
        Ev(1, 100, {{100.0, 10}}, {{101.0, 5}}),
        Ev(2, 200, {{100.0, 8}}, {{101.0, 5}}),
    };

    std::thread server([&] {
        const int raw = listener.AcceptTimeout(5000);
        if (raw < 0) {
            return;
        }
        UdsConn conn(raw);
        if (ServeCreateQueues(conn, registry).status != AckStatus::Ok) {
            return;
        }
        SessionConfig cfg = MakeCfg("pop-disc", std::move(events));
        cfg.drain_timeout_ms = 5'000;
        cfg.conn_stop = &conn_stop;
        PopulationSession session(conn, registry, std::move(cfg));
        status = session.Run();
    });

    std::thread client([&] {
        const int raw = UdsConnect(path);
        if (raw < 0) {
            return;
        }
        UdsConn conn(raw);
        const auto ack = RequestCreateQueues(conn, CreateQueues{.population_id = "pop-disc"});
        if (ack.status != AckStatus::Ok) {
            return;
        }

        SpscBus out(registry.FindOut(ack.out_queue));
        SpscBus in(registry.FindIn(ack.in_queue));

        if (!in.TrySend(BusMsgType::Open, EncodeBusOpen(MakeTestOpen("pop-disc", 1)))) {
            return;
        }

        BusMsgType type{};
        std::vector<std::uint8_t> payload;
        if (!RecvMessage(out, type, payload) || type != BusMsgType::OpenAck) {
            return;
        }
        if (!RecvMessage(out, type, payload) || type != BusMsgType::Tick) {
            return;
        }

        const auto started = std::chrono::steady_clock::now();
        conn_stop.store(true);
        if (auto* q = registry.FindIn(ack.in_queue)) {
            q->Notify();
        }
        if (auto* q = registry.FindOut(ack.out_queue)) {
            q->Notify();
        }
        if (!WaitSessionEnded(conn, ended)) {
            return;
        }
        const auto waited = std::chrono::steady_clock::now() - started;
        EXPECT_LT(waited, std::chrono::milliseconds(1000));
        (void)in.TrySend(BusMsgType::Close, EncodeBusClose());
    });

    server.join();
    client.join();

    EXPECT_EQ(status, FinishSessionStatus::ClosedByClient);
    EXPECT_EQ(ended.status, SessionEndStatus::Fatal);
    EXPECT_EQ(ended.reason_code, ErrorCode::Internal);
    EXPECT_EQ(ended.message, "engine disconnected");
    EXPECT_EQ(registry.size(), 0u);
}

TEST(PopulationSession, UnexpectedMessageIsFatal) {
    // Advance before Open → Allowed() rejects → Error + SessionEnded{fatal}.
    const std::string path = TempSockPath();
    auto listener = UdsListener::Bind(path);
    QueueRegistry registry;

    FinishSessionStatus status = FinishSessionStatus::Failed;
    SessionEnded ended;

    std::thread server([&] {
        const int raw = listener.AcceptTimeout(5000);
        if (raw < 0) {
            return;
        }
        UdsConn conn(raw);
        if (ServeCreateQueues(conn, registry).status != AckStatus::Ok) {
            return;
        }
        PopulationSession session(conn, registry,
                                  MakeCfg("pop-f", {Ev(1, 1, {{1.0, 1}}, {{2.0, 1}})}));
        status = session.Run();
    });

    std::thread client([&] {
        const int raw = UdsConnect(path);
        if (raw < 0) {
            return;
        }
        UdsConn conn(raw);
        const auto ack = RequestCreateQueues(conn, CreateQueues{.population_id = "pop-f"});
        if (ack.status != AckStatus::Ok) {
            return;
        }

        SpscBus out(registry.FindOut(ack.out_queue));
        SpscBus in(registry.FindIn(ack.in_queue));

        if (!in.TrySend(BusMsgType::Advance, EncodeBusAdvance())) {
            return;
        }

        BusMsgType type{};
        std::vector<std::uint8_t> payload;
        ASSERT_TRUE(RecvMessage(out, type, payload));
        EXPECT_EQ(type, BusMsgType::Error);
        transport::BusError err;
        ASSERT_TRUE(DecodeBusError(payload.data(), payload.size(), err));
        EXPECT_FALSE(err.message.empty());

        ASSERT_TRUE(WaitSessionEnded(conn, ended));
        EXPECT_FALSE(ended.message.empty());
        (void)in.TrySend(BusMsgType::Close, EncodeBusClose());
    });

    server.join();
    client.join();

    EXPECT_EQ(status, FinishSessionStatus::ClosedByClient);
    EXPECT_EQ(ended.status, SessionEndStatus::Fatal);
    EXPECT_EQ(registry.size(), 0u);
}

TEST(PopulationSession, BadOpenZeroDeltaIsFatal) {
    // Broken Open (Δ=0) → OpenAck ERROR + SessionEnded{fatal}; not recoverable.
    const std::string path = TempSockPath();
    auto listener = UdsListener::Bind(path);
    QueueRegistry registry;

    FinishSessionStatus status = FinishSessionStatus::Failed;
    SessionEnded ended;
    BusOpenAck open_ack;

    std::thread server([&] {
        const int raw = listener.AcceptTimeout(5000);
        if (raw < 0) {
            return;
        }
        UdsConn conn(raw);
        if (ServeCreateQueues(conn, registry).status != AckStatus::Ok) {
            return;
        }
        PopulationSession session(conn, registry,
                                  MakeCfg("pop-bad", {Ev(1, 1, {{1.0, 1}}, {{2.0, 1}})}));
        status = session.Run();
    });

    std::thread client([&] {
        const int raw = UdsConnect(path);
        if (raw < 0) {
            return;
        }
        UdsConn conn(raw);
        const auto ack = RequestCreateQueues(conn, CreateQueues{.population_id = "pop-bad"});
        if (ack.status != AckStatus::Ok) {
            return;
        }

        SpscBus out(registry.FindOut(ack.out_queue));
        SpscBus in(registry.FindIn(ack.in_queue));

        BusOpen open = MakeTestOpen("pop-bad", 1);
        open.slots[0].delta_ns = 0;
        if (!in.TrySend(BusMsgType::Open, EncodeBusOpen(open))) {
            return;
        }

        BusMsgType type{};
        std::vector<std::uint8_t> payload;
        ASSERT_TRUE(RecvMessage(out, type, payload));
        EXPECT_EQ(type, BusMsgType::OpenAck);
        ASSERT_TRUE(DecodeBusOpenAck(payload.data(), payload.size(), open_ack));
        EXPECT_EQ(open_ack.status, AckStatus::Error);
        EXPECT_FALSE(open_ack.message.empty());

        // FinishFatal also best-effort Error before SessionEnded.
        while (RecvMessage(out, type, payload, std::chrono::milliseconds(50))) {
            if (type == BusMsgType::Error) {
                break;
            }
        }

        ASSERT_TRUE(WaitSessionEnded(conn, ended));
        EXPECT_FALSE(ended.message.empty());
        (void)in.TrySend(BusMsgType::Close, EncodeBusClose());
    });

    server.join();
    client.join();

    EXPECT_EQ(status, FinishSessionStatus::ClosedByClient);
    EXPECT_EQ(ended.status, SessionEndStatus::Fatal);
    EXPECT_EQ(open_ack.status, AckStatus::Error);
    EXPECT_EQ(registry.size(), 0u);
}

TEST(PopulationSession, BadOpenWrongPopulationIdIsFatal) {
    const std::string path = TempSockPath();
    auto listener = UdsListener::Bind(path);
    QueueRegistry registry;

    FinishSessionStatus status = FinishSessionStatus::Failed;
    SessionEnded ended;
    BusOpenAck open_ack;

    std::thread server([&] {
        const int raw = listener.AcceptTimeout(5000);
        if (raw < 0) {
            return;
        }
        UdsConn conn(raw);
        if (ServeCreateQueues(conn, registry).status != AckStatus::Ok) {
            return;
        }
        PopulationSession session(conn, registry,
                                  MakeCfg("pop-id", {Ev(1, 1, {{1.0, 1}}, {{2.0, 1}})}));
        status = session.Run();
    });

    std::thread client([&] {
        const int raw = UdsConnect(path);
        if (raw < 0) {
            return;
        }
        UdsConn conn(raw);
        const auto ack = RequestCreateQueues(conn, CreateQueues{.population_id = "pop-id"});
        if (ack.status != AckStatus::Ok) {
            return;
        }

        SpscBus out(registry.FindOut(ack.out_queue));
        SpscBus in(registry.FindIn(ack.in_queue));

        // Wire Open id does not match the UDS/session population_id.
        if (!in.TrySend(BusMsgType::Open, EncodeBusOpen(MakeTestOpen("other-pop", 1)))) {
            return;
        }

        BusMsgType type{};
        std::vector<std::uint8_t> payload;
        ASSERT_TRUE(RecvMessage(out, type, payload));
        EXPECT_EQ(type, BusMsgType::OpenAck);
        ASSERT_TRUE(DecodeBusOpenAck(payload.data(), payload.size(), open_ack));
        EXPECT_EQ(open_ack.status, AckStatus::Error);

        ASSERT_TRUE(WaitSessionEnded(conn, ended));
        (void)in.TrySend(BusMsgType::Close, EncodeBusClose());
    });

    server.join();
    client.join();

    EXPECT_EQ(status, FinishSessionStatus::ClosedByClient);
    EXPECT_EQ(ended.status, SessionEndStatus::Fatal);
    EXPECT_EQ(registry.size(), 0u);
}

TEST(PopulationSession, ProtocolOpenAfterTickIsFatal) {
    // Second Open after Tick is not Allowed in AwaitOrderOrAdvance.
    const std::string path = TempSockPath();
    auto listener = UdsListener::Bind(path);
    QueueRegistry registry;

    FinishSessionStatus status = FinishSessionStatus::Failed;
    SessionEnded ended;

    auto events = std::vector<SnapshotEvent>{
        Ev(1, 100, {{100.0, 10}}, {{101.0, 5}}),
        Ev(2, 200, {{100.0, 8}}, {{101.0, 5}}),
    };

    std::thread server([&] {
        const int raw = listener.AcceptTimeout(5000);
        if (raw < 0) {
            return;
        }
        UdsConn conn(raw);
        if (ServeCreateQueues(conn, registry).status != AckStatus::Ok) {
            return;
        }
        PopulationSession session(conn, registry, MakeCfg("pop-reopen", std::move(events)));
        status = session.Run();
    });

    std::thread client([&] {
        const int raw = UdsConnect(path);
        if (raw < 0) {
            return;
        }
        UdsConn conn(raw);
        const auto ack = RequestCreateQueues(conn, CreateQueues{.population_id = "pop-reopen"});
        if (ack.status != AckStatus::Ok) {
            return;
        }

        SpscBus out(registry.FindOut(ack.out_queue));
        SpscBus in(registry.FindIn(ack.in_queue));

        if (!in.TrySend(BusMsgType::Open, EncodeBusOpen(MakeTestOpen("pop-reopen", 1)))) {
            return;
        }

        BusMsgType type{};
        std::vector<std::uint8_t> payload;
        ASSERT_TRUE(RecvMessage(out, type, payload));
        EXPECT_EQ(type, BusMsgType::OpenAck);
        ASSERT_TRUE(RecvMessage(out, type, payload));
        EXPECT_EQ(type, BusMsgType::Tick);

        // Illegal: Open again mid-run.
        if (!in.TrySend(BusMsgType::Open, EncodeBusOpen(MakeTestOpen("pop-reopen", 1)))) {
            return;
        }

        ASSERT_TRUE(RecvMessage(out, type, payload));
        EXPECT_EQ(type, BusMsgType::Error);

        ASSERT_TRUE(WaitSessionEnded(conn, ended));
        EXPECT_EQ(ended.status, SessionEndStatus::Fatal);
        EXPECT_FALSE(ended.message.empty());
        (void)in.TrySend(BusMsgType::Close, EncodeBusClose());
    });

    server.join();
    client.join();

    EXPECT_EQ(status, FinishSessionStatus::ClosedByClient);
    EXPECT_EQ(ended.status, SessionEndStatus::Fatal);
    EXPECT_EQ(registry.size(), 0u);
}

TEST(PopulationSession, BadOrderBatchUnknownSlotIsFatal) {
    // Submit reject → OrdersAck ERROR + SessionEnded{fatal} (recoverable later).
    const std::string path = TempSockPath();
    auto listener = UdsListener::Bind(path);
    QueueRegistry registry;

    FinishSessionStatus status = FinishSessionStatus::Failed;
    SessionEnded ended;
    BusOrdersAck orders_ack;

    auto events = std::vector<SnapshotEvent>{
        Ev(1, 100, {{100.0, 10}}, {{101.0, 5}}),
        Ev(2, 200, {{100.0, 8}}, {{101.0, 5}}),
    };

    std::thread server([&] {
        const int raw = listener.AcceptTimeout(5000);
        if (raw < 0) {
            return;
        }
        UdsConn conn(raw);
        if (ServeCreateQueues(conn, registry).status != AckStatus::Ok) {
            return;
        }
        PopulationSession session(conn, registry, MakeCfg("pop-ord", std::move(events)));
        status = session.Run();
    });

    std::thread client([&] {
        const int raw = UdsConnect(path);
        if (raw < 0) {
            return;
        }
        UdsConn conn(raw);
        const auto ack = RequestCreateQueues(conn, CreateQueues{.population_id = "pop-ord"});
        if (ack.status != AckStatus::Ok) {
            return;
        }

        SpscBus out(registry.FindOut(ack.out_queue));
        SpscBus in(registry.FindIn(ack.in_queue));

        if (!in.TrySend(BusMsgType::Open, EncodeBusOpen(MakeTestOpen("pop-ord", 1)))) {
            return;
        }

        BusMsgType type{};
        std::vector<std::uint8_t> payload;
        if (!RecvMessage(out, type, payload) || type != BusMsgType::OpenAck) {
            return;
        }
        if (!RecvMessage(out, type, payload) || type != BusMsgType::Tick) {
            return;
        }

        BusOrderBatch batch;
        batch.orders.push_back(BusOrder{
            .slot_id = 99,  // unknown
            .client_order_id = 1,
            .component_id = "SPOT",
            .side = BusSide::Buy,
            .price = BusPrice{.whole = 100, .frac = 0},
            .qty = 1,
            .tif = BusTimeInForce::Day,
        });
        if (!in.TrySend(BusMsgType::OrderBatch, EncodeBusOrderBatch(batch))) {
            return;
        }

        ASSERT_TRUE(RecvMessage(out, type, payload));
        EXPECT_EQ(type, BusMsgType::OrdersAck);
        ASSERT_TRUE(DecodeBusOrdersAck(payload.data(), payload.size(), orders_ack));
        EXPECT_EQ(orders_ack.status, AckStatus::Error);
        EXPECT_FALSE(orders_ack.message.empty());

        while (RecvMessage(out, type, payload, std::chrono::milliseconds(50))) {
            if (type == BusMsgType::Error) {
                break;
            }
        }

        ASSERT_TRUE(WaitSessionEnded(conn, ended));
        EXPECT_EQ(ended.status, SessionEndStatus::Fatal);
        EXPECT_FALSE(ended.message.empty());
        (void)in.TrySend(BusMsgType::Close, EncodeBusClose());
    });

    server.join();
    client.join();

    EXPECT_EQ(status, FinishSessionStatus::ClosedByClient);
    EXPECT_EQ(ended.status, SessionEndStatus::Fatal);
    EXPECT_EQ(orders_ack.status, AckStatus::Error);
    EXPECT_EQ(registry.size(), 0u);
}

TEST(PopulationSession, TruncatedOrderBatchIsFatal) {
    // Undecodable OrderBatch → fatal (no OrdersAck).
    const std::string path = TempSockPath();
    auto listener = UdsListener::Bind(path);
    QueueRegistry registry;

    FinishSessionStatus status = FinishSessionStatus::Failed;
    SessionEnded ended;

    auto events = std::vector<SnapshotEvent>{
        Ev(1, 100, {{100.0, 10}}, {{101.0, 5}}),
        Ev(2, 200, {{100.0, 8}}, {{101.0, 5}}),
    };

    std::thread server([&] {
        const int raw = listener.AcceptTimeout(5000);
        if (raw < 0) {
            return;
        }
        UdsConn conn(raw);
        if (ServeCreateQueues(conn, registry).status != AckStatus::Ok) {
            return;
        }
        PopulationSession session(conn, registry, MakeCfg("pop-trunc", std::move(events)));
        status = session.Run();
    });

    std::thread client([&] {
        const int raw = UdsConnect(path);
        if (raw < 0) {
            return;
        }
        UdsConn conn(raw);
        const auto ack = RequestCreateQueues(conn, CreateQueues{.population_id = "pop-trunc"});
        if (ack.status != AckStatus::Ok) {
            return;
        }

        SpscBus out(registry.FindOut(ack.out_queue));
        SpscBus in(registry.FindIn(ack.in_queue));

        if (!in.TrySend(BusMsgType::Open, EncodeBusOpen(MakeTestOpen("pop-trunc", 1)))) {
            return;
        }

        BusMsgType type{};
        std::vector<std::uint8_t> payload;
        if (!RecvMessage(out, type, payload) || type != BusMsgType::OpenAck) {
            return;
        }
        if (!RecvMessage(out, type, payload) || type != BusMsgType::Tick) {
            return;
        }

        BusOrderBatch batch;
        batch.orders.push_back(BusOrder{
            .slot_id = 1,
            .client_order_id = 1,
            .component_id = "SPOT",
            .side = BusSide::Buy,
            .price = BusPrice{.whole = 100, .frac = 0},
            .qty = 1,
            .tif = BusTimeInForce::Day,
        });
        auto bytes = EncodeBusOrderBatch(batch);
        ASSERT_GT(bytes.size(), 4u);
        bytes.resize(bytes.size() - 1);
        if (!in.TrySend(BusMsgType::OrderBatch, bytes)) {
            return;
        }

        ASSERT_TRUE(RecvMessage(out, type, payload));
        EXPECT_EQ(type, BusMsgType::Error);

        ASSERT_TRUE(WaitSessionEnded(conn, ended));
        EXPECT_EQ(ended.status, SessionEndStatus::Fatal);
        (void)in.TrySend(BusMsgType::Close, EncodeBusClose());
    });

    server.join();
    client.join();

    EXPECT_EQ(status, FinishSessionStatus::ClosedByClient);
    EXPECT_EQ(ended.status, SessionEndStatus::Fatal);
    EXPECT_EQ(registry.size(), 0u);
}

static SessionEnded ExpectFatalOnAdvance(const BusOpen& open, SessionConfig cfg) {
    const std::string path = TempSockPath();
    auto listener = UdsListener::Bind(path);
    QueueRegistry registry;

    FinishSessionStatus status = FinishSessionStatus::Failed;
    SessionEnded ended;

    std::thread server([&] {
        const int raw = listener.AcceptTimeout(5000);
        if (raw < 0) {
            return;
        }
        UdsConn conn(raw);
        if (ServeCreateQueues(conn, registry).status != AckStatus::Ok) {
            return;
        }
        PopulationSession session(conn, registry, std::move(cfg));
        status = session.Run();
    });

    std::thread client([&] {
        const int raw = UdsConnect(path);
        if (raw < 0) {
            return;
        }
        UdsConn conn(raw);
        const auto ack = RequestCreateQueues(conn, CreateQueues{.population_id = open.population_id});
        if (ack.status != AckStatus::Ok) {
            return;
        }

        SpscBus out(registry.FindOut(ack.out_queue));
        SpscBus in(registry.FindIn(ack.in_queue));

        if (!in.TrySend(BusMsgType::Open, EncodeBusOpen(open))) {
            return;
        }

        BusMsgType type{};
        std::vector<std::uint8_t> payload;
        ASSERT_TRUE(RecvMessage(out, type, payload));
        EXPECT_EQ(type, BusMsgType::OpenAck);
        BusOpenAck open_ack;
        ASSERT_TRUE(DecodeBusOpenAck(payload.data(), payload.size(), open_ack));
        EXPECT_EQ(open_ack.status, AckStatus::Ok);

        ASSERT_TRUE(RecvMessage(out, type, payload));
        EXPECT_EQ(type, BusMsgType::Tick);
        BusTick tick;
        ASSERT_TRUE(DecodeBusTick(payload.data(), payload.size(), tick));
        EXPECT_EQ(tick.pop_ts_ns, 100u);

        ASSERT_TRUE(in.TrySend(BusMsgType::Advance, EncodeBusAdvance()));

        ASSERT_TRUE(RecvMessage(out, type, payload));
        EXPECT_EQ(type, BusMsgType::Error);
        if (type != BusMsgType::Error) {
            (void)in.TrySend(BusMsgType::Close, EncodeBusClose());
            return;
        }
        transport::BusError err;
        ASSERT_TRUE(DecodeBusError(payload.data(), payload.size(), err));
        EXPECT_FALSE(err.message.empty());

        ASSERT_TRUE(WaitSessionEnded(conn, ended));
        EXPECT_EQ(ended.reason_code, err.code);
        EXPECT_EQ(ended.message, err.message);
        (void)in.TrySend(BusMsgType::Close, EncodeBusClose());
    });

    server.join();
    client.join();

    EXPECT_EQ(status, FinishSessionStatus::ClosedByClient);
    EXPECT_EQ(ended.status, SessionEndStatus::Fatal);
    EXPECT_EQ(registry.size(), 0u);
    return ended;
}

TEST(PopulationSession, DuplicateTimestampOnAdvanceIsFatal) {
    // A tape error ends only the affected population.
    auto cfg = MakeCfg("pop-dup", {
        Ev(1, 100, {{100.0, 10}}, {{101.0, 5}}),
        Ev(2, 200, {{100.0, 10}}, {{101.0, 5}}),
        Ev(3, 200, {{100.01, 10}}, {{101.0, 5}}),
    });
    ExpectFatalOnAdvance(MakeTestOpen("pop-dup", 1), std::move(cfg));
}

TEST(PopulationSession, OversizeRepeatedKeyframesReportBusLimit) {
    // The shared seed fits, but the next tick repeats 96 deep books across 32 slots.
    auto open = MakeTestOpen("pop-large", 32);
    const auto component = open.components.front();
    for (int i = 1; i < 96; ++i) {
        open.components.push_back(component);
        open.components.back().component_id += std::to_string(i);
    }
    SessionConfig cfg;
    cfg.population_id = open.population_id;
    cfg.drain_timeout_ms = 2'000;
    cfg.source_snapshot_keyframes = true;
    cfg.make_tape = [](const BusComponent&) {
        std::vector<Level> bids, asks;
        for (int i = 0; i < 64; ++i) {
            bids.push_back({100.0 - i * 0.01, 10});
            asks.push_back({101.0 + i * 0.01, 10});
        }
        return std::make_unique<FakeTape>(
            std::vector{Ev(1, 100, bids, asks), Ev(2, 200, bids, asks)});
    };
    const auto ended = ExpectFatalOnAdvance(open, std::move(cfg));
    EXPECT_EQ(ended.reason_code, ErrorCode::Internal);
    const std::string prefix = "Tick size ";
    ASSERT_TRUE(ended.message.starts_with(prefix));
    EXPECT_GT(std::stoull(ended.message.substr(prefix.size())), transport::kMaxLogicalBusBytes);
    EXPECT_TRUE(ended.message.ends_with("bus limit " +
                                      std::to_string(transport::kMaxLogicalBusBytes) + " bytes"));
}

class DeepSeed : public ::testing::TestWithParam<bool> {};

TEST_P(DeepSeed, SharesCommonBooksAcrossDifferentLags) {
    const bool stamped = GetParam();
    constexpr std::uint64_t ms = 1'000'000;
    constexpr auto start = 100 * ms;
    auto open = MakeTestOpen("pop-lag-seed", 32);
    open.step_ns = 100 * ms;
    for (auto& slot : open.slots) {
        slot.md_lag_ns = slot.slot_id == 1 ? 20 * ms : 60 * ms;
    }
    open.components.resize(96, open.components.front());
    for (std::size_t i = 0; i < open.components.size(); ++i) {
        auto& component = open.components[i];
        component.component_id = "SPOT" + std::to_string(i);
        component.sec_code = component.component_id;
    }

    const auto path = TempSockPath();
    auto listener = UdsListener::Bind(path);
    QueueRegistry registry;
    std::jthread server([&] {
        const int raw = listener.AcceptTimeout(5000);
        ASSERT_GE(raw, 0);
        UdsConn conn(raw);
        ASSERT_EQ(ServeCreateQueues(conn, registry).status, AckStatus::Ok);
        SessionConfig cfg;
        cfg.population_id = open.population_id;
        cfg.drain_timeout_ms = 2'000;
        cfg.make_tape = [stamped](const BusComponent& component) {
            std::vector<Level> bids, asks;
            for (int i = 0; i < 64; ++i) {
                bids.push_back({100.0 - i * 0.01, 10});
                asks.push_back({101.0 + i * 0.01, 10});
            }
            auto events = std::vector{Ev(1, start, bids, asks), Ev(2, start + 50 * ms, bids, asks)};
            if (stamped && component.component_id != "SPOT0") events.pop_back();
            for (auto& event : events) event.symbol = component.sec_code;
            return std::make_unique<FakeTape>(std::move(events));
        };
        PopulationSession session(conn, registry, std::move(cfg));
        EXPECT_EQ(session.Run(), FinishSessionStatus::ClosedByClient);
    });

    const int raw = UdsConnect(path);
    ASSERT_GE(raw, 0);
    UdsConn conn(raw);
    const auto ack = RequestCreateQueues(
        conn, CreateQueues{.population_id = open.population_id, .source_timestamps = stamped});
    ASSERT_EQ(ack.status, AckStatus::Ok);
    EXPECT_EQ(ack.message, stamped ? transport::kSourceTimestamps : transport::kSlotObservations);
    SpscBus out(registry.FindOut(ack.out_queue));
    SpscBus in(registry.FindIn(ack.in_queue));
    ASSERT_TRUE(in.TrySend(BusMsgType::Open, EncodeBusOpen(open)));
    BusMsgType type{};
    std::vector<std::uint8_t> payload;
    ASSERT_TRUE(RecvMessage(out, type, payload));
    ASSERT_EQ(type, BusMsgType::OpenAck);
    BusOpenAck open_ack;
    ASSERT_TRUE(DecodeBusOpenAck(payload.data(), payload.size(), open_ack));
    ASSERT_EQ(open_ack.status, AckStatus::Ok) << open_ack.message;

    // All slots initially lag behind the first snapshot.
    BusTick tick;
    ASSERT_TRUE(RecvMessage(out, type, payload));
    ASSERT_EQ(type, BusMsgType::Tick);
    ASSERT_TRUE(DecodeBusTick(payload.data(), payload.size(), tick));
    EXPECT_EQ(tick.pop_ts_ns, start);
    EXPECT_EQ(tick.n_books, 0u);
    ASSERT_EQ(tick.slots.size(), open.slots.size());
    for (const auto& slot : tick.slots) EXPECT_EQ(slot.n_books, 0u);

    // Only slot 1 sees the second snapshot. Legacy books all have equal
    // levels. With timestamps only SPOT0 needs an individual seed.
    ASSERT_TRUE(in.TrySend(BusMsgType::Advance, EncodeBusAdvance()));
    ASSERT_TRUE(RecvMessage(out, type, payload));
    ASSERT_EQ(type, BusMsgType::Tick);
    ASSERT_TRUE(DecodeBusTick(payload.data(), payload.size(), tick));
    EXPECT_EQ(tick.pop_ts_ns, start + 100 * ms);
    ASSERT_EQ(tick.n_books, open.components.size() - (stamped ? 1 : 0));
    for (std::size_t i = 0; i < tick.n_books; ++i) {
        const auto& book = tick.books[i];
        EXPECT_EQ(book.component_id, open.components[i + (stamped ? 1 : 0)].component_id);
        EXPECT_EQ(book.source_ts_ns, stamped ? std::optional{start} : std::nullopt);
        EXPECT_EQ(book.bids.size(), 64u);
        EXPECT_EQ(book.asks.size(), 64u);
    }
    ASSERT_EQ(tick.slots.size(), open.slots.size());
    for (const auto& slot : tick.slots) {
        ASSERT_EQ(slot.n_books, stamped ? 1u : 0u);
        if (!stamped) continue;
        EXPECT_EQ(slot.books[0].component_id, "SPOT0");
        EXPECT_EQ(slot.books[0].source_ts_ns, slot.slot_id == 1 ? start + 50 * ms : start);
    }

    ASSERT_TRUE(in.TrySend(BusMsgType::Advance, EncodeBusAdvance()));
    ASSERT_TRUE(RecvMessage(out, type, payload));
    ASSERT_EQ(type, BusMsgType::End);
    EXPECT_TRUE(DecodeBusEnd(payload.data(), payload.size()));
    SessionEnded ended;
    ASSERT_TRUE(WaitSessionEnded(conn, ended));
    EXPECT_EQ(ended.status, SessionEndStatus::Ok);
    ASSERT_TRUE(in.TrySend(BusMsgType::Close, EncodeBusClose()));
}

INSTANTIATE_TEST_SUITE_P(LegacyAndStamped, DeepSeed, ::testing::Bool());

TEST(PopulationSession, FullRingTimeoutIsFatal) {
    // First tick is larger than the ring. Nobody reads it, so the send waits
    // out drain_timeout and the session ends fatal.
    constexpr int kSlots = 5000;
    constexpr int kLevels = 10;
    std::vector<Level> bids;
    std::vector<Level> asks;
    bids.reserve(kLevels);
    asks.reserve(kLevels);
    for (int i = 0; i < kLevels; ++i) {
        bids.push_back(Level{100.0 - i * 0.01, 10});
        asks.push_back(Level{101.0 + i * 0.01, 10});
    }

    const std::string path = TempSockPath();
    auto listener = UdsListener::Bind(path);
    QueueRegistry registry;

    FinishSessionStatus status = FinishSessionStatus::Failed;
    SessionEnded ended;

    std::thread server([&] {
        const int raw = listener.AcceptTimeout(5000);
        if (raw < 0) {
            return;
        }
        UdsConn conn(raw);
        if (ServeCreateQueues(conn, registry).status != AckStatus::Ok) {
            return;
        }
        SessionConfig cfg = MakeCfg("pop-full", {Ev(1, 100, bids, asks)});
        cfg.drain_timeout_ms = 300;
        PopulationSession session(conn, registry, std::move(cfg));
        status = session.Run();
    });

    std::thread client([&] {
        const int raw = UdsConnect(path);
        if (raw < 0) {
            return;
        }
        UdsConn conn(raw);
        const auto ack = RequestCreateQueues(conn, CreateQueues{.population_id = "pop-full"});
        if (ack.status != AckStatus::Ok) {
            return;
        }

        SpscBus in(registry.FindIn(ack.in_queue));
        BusOpen open = MakeTestOpen("pop-full", kSlots);
        if (!in.TrySend(BusMsgType::Open, EncodeBusOpen(open))) {
            return;
        }

        ASSERT_TRUE(WaitSessionEnded(conn, ended));
        EXPECT_EQ(ended.status, SessionEndStatus::Fatal);
        EXPECT_EQ(ended.reason_code, ErrorCode::DrainTimeout);
        EXPECT_FALSE(ended.message.empty());
        (void)in.TrySend(BusMsgType::Close, EncodeBusClose());
    });

    server.join();
    client.join();

    EXPECT_EQ(status, FinishSessionStatus::ClosedByClient);
    EXPECT_EQ(ended.status, SessionEndStatus::Fatal);
    EXPECT_EQ(ended.reason_code, ErrorCode::DrainTimeout);
    EXPECT_EQ(registry.size(), 0u);
}

class LastCommonAfterForeignOrder : public ::testing::TestWithParam<std::tuple<bool, bool>> {};

TEST_P(LastCommonAfterForeignOrder, DeliversFinalObservationBeforeEof) {
    constexpr std::uint64_t ms = 1'000'000;
    for (bool journal : {false, true}) {
        SCOPED_TRACE(journal);
        for (bool active_b : {false, true}) {
            SCOPED_TRACE(active_b);
            auto open = MakeTestOpen("last-common", 2);
            const auto [opt_in, early_a] = GetParam();
            // A always fills just after the grid. If submitted early, only
            // an active B sends a batch on the final common tick. Otherwise
            // B can consume the last row halfway to the grid.
            const std::uint64_t delay_b = journal ? 120'000 * ms : 5 * ms;
            const auto grid = 2 * delay_b;
            const BusPrice crossing{.whole = journal ? 54 : 100};
            const BusPrice passive{.whole = journal ? 52 : 99};
            open.step_ns = grid;
            open.slots[0].delta_ns = early_a ? grid + ms : ms;
            open.slots[1].delta_ns = delay_b;
            if (journal) {
                open.components[0].sec_code = "*";
                open.components[0].tick_size = "0.001";
                open.components[0].dataset_path = std::string(CMF_TESTDATA_DIR) +
                    "/dataset/bbo_1m/20250101/GLBX-TEST";
            }
            const auto path = TempSockPath();
            auto listener = UdsListener::Bind(path);
            QueueRegistry registry;
            std::jthread server([&] {
                const int raw = listener.AcceptTimeout(5000);
                ASSERT_GE(raw, 0);
                UdsConn conn(raw);
                ASSERT_EQ(ServeCreateQueues(conn, registry).status, AckStatus::Ok);
                auto cfg = MakeCfg(open.population_id, {
                    Ev(1, 100 * ms, {{99, 1}}, {{101, 1}}),
                    Ev(2, 104 * ms, {{99, 1}}, {{100, 1}})});
                PopulationSession session(conn, registry, std::move(cfg));
                EXPECT_EQ(session.Run(), FinishSessionStatus::ClosedByClient);
            });

            const int raw = UdsConnect(path);
            ASSERT_GE(raw, 0);
            UdsConn conn(raw);
            const auto ack = RequestCreateQueues(conn, CreateQueues{.population_id = open.population_id});
            ASSERT_EQ(ack.status, AckStatus::Ok);
            EXPECT_EQ(ack.message, transport::kSlotObservations);
            open.slot_observations = opt_in && ack.message == transport::kSlotObservations;
            SpscBus out(registry.FindOut(ack.out_queue));
            SpscBus in(registry.FindIn(ack.in_queue));
            ASSERT_TRUE(in.TrySend(BusMsgType::Open, EncodeBusOpen(open)));
            BusMsgType type{};
            std::vector<std::uint8_t> payload;
            ASSERT_TRUE(RecvMessage(out, type, payload));
            ASSERT_EQ(type, BusMsgType::OpenAck);

            bool eof = false;
            std::uint64_t start = 0;
            std::uint64_t fills_a = 0;
            int ticks = 0;
            while (true) {
                ASSERT_TRUE(RecvMessage(out, type, payload));
                if (type == BusMsgType::End) break;
                ASSERT_EQ(type, BusMsgType::Tick);
                ASSERT_LE(++ticks, 4);
                BusTick tick;
                ASSERT_TRUE(DecodeBusTick(payload.data(), payload.size(), tick));
                ASSERT_EQ(tick.slots.size(), 2u);
                if (ticks == 1) start = tick.pop_ts_ns;
                const auto elapsed = tick.pop_ts_ns - start;
                EXPECT_EQ(tick.market_drain, opt_in && elapsed > grid);
                EXPECT_EQ(tick.slots[0].observe, !opt_in || elapsed == 0 ||
                          elapsed == grid || elapsed == grid + ms);
                EXPECT_EQ(tick.slots[1].observe, !opt_in || elapsed != grid + ms);
                if (elapsed == grid) {
                    EXPECT_GT(tick.slots[0].n_books, 0u);
                }
                for (const auto& trade : tick.slots[0].trades) {
                    EXPECT_EQ(elapsed, grid + ms);
                    EXPECT_EQ(trade.exec_type, transport::BusExecType::Fill);
                    fills_a += trade.qty;
                }
                // Honor the population-wide stop signal as the client does.
                const bool send_b = active_b && (early_a ? elapsed == grid :
                                                (elapsed == 0 || elapsed == delay_b));
                const bool send_a = elapsed == (early_a ? 0 : grid);
                if (!eof && (send_b || send_a)) {
                    BusOrderBatch batch;
                    batch.orders.push_back(BusOrder{
                        .slot_id = send_b ? 2u : 1u,
                        .client_order_id = elapsed == delay_b ? 2u : 1u,
                        .component_id = journal ? "SILZ5" : "SPOT",
                        .side = BusSide::Buy,
                        .price = send_b ? passive : crossing,
                        .qty = 1, .tif = BusTimeInForce::Ioc});
                    ASSERT_TRUE(in.TrySend(BusMsgType::OrderBatch, EncodeBusOrderBatch(batch)));
                    ASSERT_TRUE(RecvMessage(out, type, payload));
                    ASSERT_EQ(type, BusMsgType::OrdersAck);
                    BusOrdersAck response;
                    ASSERT_TRUE(DecodeBusOrdersAck(payload.data(), payload.size(), response));
                    ASSERT_EQ(response.status, AckStatus::Ok);
                    eof = response.message == "market_eof=true";
                    EXPECT_EQ(eof, elapsed == grid);
                }
                ASSERT_TRUE(in.TrySend(BusMsgType::Advance, EncodeBusAdvance()));
            }
            EXPECT_EQ(ticks, active_b ? 4 : 3);
            EXPECT_EQ(eof, !early_a || active_b);
            EXPECT_EQ(fills_a, 1u);
            SessionEnded ended;
            ASSERT_TRUE(WaitSessionEnded(conn, ended));
            EXPECT_EQ(ended.status, SessionEndStatus::Ok);
            ASSERT_TRUE(in.TrySend(BusMsgType::Close, EncodeBusClose()));
        }
    }
}

INSTANTIATE_TEST_SUITE_P(LegacyAndOptIn, LastCommonAfterForeignOrder,
                         ::testing::Combine(::testing::Bool(), ::testing::Bool()));

// The entire Jan 2 journal is one SILZ5 snapshot at 00:01 UTC.
constexpr std::uint64_t kJournalTs = 1'735'776'060'000'000'000ULL;

BusOpen MakeMixedOpen() {
    auto open = MakeTestOpen("mixed-open", 1);
    open.components.push_back(BusComponent{
        .component_id = "FUT", .role = BusAssetRole::Future,
        .dataset_path = std::string(CMF_TESTDATA_DIR) + "/dataset/bbo_1m/20250102/GLBX-TEST",
        .class_code = "GLBX", .sec_code = "*", .tick_size = "0.001"});
    return open;
}

SessionConfig MakeMixedCfg(const BusOpen& open, std::vector<SnapshotEvent> spot) {
    SessionConfig cfg;
    cfg.population_id = open.population_id;
    cfg.make_tape = [spot = std::move(spot)](const BusComponent& component) mutable -> population::TapePtr {
        if (component.component_id == "SPOT") return std::make_unique<FakeTape>(std::move(spot));
        return dataset::MakeTape(component.dataset_path, component.sec_code);
    };
    return cfg;
}

TEST(PopulationSession, MixedOpenRejectsIdConflictOnFirstTick) {
    auto open = MakeMixedOpen();
    open.components.front().component_id = "SILZ5";
    ExpectOpenRejected(open.population_id, open, "conflicts with named component_id SILZ5", kJournalTs);
}

TEST(PopulationSession, MixedOpenReservesEmptyNamedTapeOnFirstTick) {
    auto open = MakeMixedOpen();
    auto& empty = open.components.front();
    empty.component_id = "SILZ5";
    empty.dataset_path = open.components.back().dataset_path;
    empty.sec_code = "ABSENT";
    // Use the real Feather reader. The two grids would decode 54.010 as 54.10.
    ExpectOpenRejected(open.population_id, open, "conflicts with named component_id SILZ5", std::nullopt);
}

TEST(PopulationSession, MixedOpenReservesEmptyNamedTapeOnAdvance) {
    auto open = MakeMixedOpen();
    open.components.push_back(BusComponent{
        .component_id = "SILZ5", .role = BusAssetRole::Future,
        .dataset_path = open.components.back().dataset_path,
        .class_code = "GLBX", .sec_code = "ABSENT", .tick_size = "0.01"});
    auto cfg = MakeMixedCfg(open, {Ev(1, 100, {{99, 1}}, {{101, 1}})});
    const auto ended = ExpectFatalOnAdvance(open, std::move(cfg));
    EXPECT_NE(ended.message.find("conflicts with named component_id SILZ5"), std::string::npos);
}

TEST(PopulationSession, MixedOpenReportsIdConflictOnAdvance) {
    auto open = MakeMixedOpen();
    open.components.front().component_id = "SILZ5";
    auto cfg = MakeCfg(open.population_id, {Ev(1, 100, {{99, 1}}, {{101, 1}})});
    const auto ended = ExpectFatalOnAdvance(open, std::move(cfg));
    EXPECT_NE(ended.message.find("conflicts with named component_id SILZ5"), std::string::npos);
}

class MixedOpen : public ::testing::TestWithParam<std::tuple<int, bool>> {};

TEST_P(MixedOpen, MergesBothFeedsBeforeMatchingAndDrainsAfterBothEnd) {
    constexpr std::int64_t ms = 1'000'000;
    const auto [offset_ms, fixed] = GetParam();
    const std::uint64_t named = static_cast<std::int64_t>(kJournalTs) + offset_ms * ms;
    const auto last = named + 4 * ms;
    const auto final_market = std::max(last, kJournalTs);
    auto open = MakeMixedOpen();
    // An empty tape with a distinct ID must not affect the journal or the clock.
    if (kJournalTs < named) {
        open.components.push_back(BusComponent{
            .component_id = "UNUSED", .role = BusAssetRole::Future,
            .dataset_path = open.components.back().dataset_path,
            .class_code = "GLBX", .sec_code = "ABSENT", .tick_size = "0.01"});
    }
    open.step_ns = fixed ? 2 * ms : -1;
    open.slots[0].delta_ns = 3 * ms;
    open.slot_observations = true;

    const auto arrival = named + open.slots[0].delta_ns;
    // In the -3 case the ask moves and the journal opens exactly as the IOC arrives.
    const bool simultaneous = arrival == kJournalTs;
    const auto move = simultaneous ? arrival : named + (fixed ? 1 : 2) * ms;
    const auto path = TempSockPath();
    auto listener = UdsListener::Bind(path);
    QueueRegistry registry;
    std::jthread server([&] {
        const int raw = listener.AcceptTimeout(5000);
        ASSERT_GE(raw, 0);
        UdsConn conn(raw);
        ASSERT_EQ(ServeCreateQueues(conn, registry).status, AckStatus::Ok);
        auto cfg = MakeMixedCfg(open, {
            Ev(1, named, {{99, 1}}, {{101, 1}}),
            Ev(2, move, {{99, 1}}, {{110, 1}}),
            Ev(3, last, {{99, 1}}, {{111, 1}})});
        cfg.source_snapshot_keyframes = true;
        PopulationSession session(conn, registry, std::move(cfg));
        EXPECT_EQ(session.Run(), FinishSessionStatus::ClosedByClient);
    });

    const int raw = UdsConnect(path);
    ASSERT_GE(raw, 0);
    UdsConn conn(raw);
    const auto ack = RequestCreateQueues(conn, CreateQueues{.population_id = open.population_id});
    ASSERT_EQ(ack.status, AckStatus::Ok);
    SpscBus out(registry.FindOut(ack.out_queue));
    SpscBus in(registry.FindIn(ack.in_queue));
    ASSERT_TRUE(in.TrySend(BusMsgType::Open, EncodeBusOpen(open)));
    BusMsgType type{};
    std::vector<std::uint8_t> payload;
    ASSERT_TRUE(RecvMessage(out, type, payload));
    ASSERT_EQ(type, BusMsgType::OpenAck);

    // The second IOC arrives after both feeds end.
    struct ExpectedTick {
        std::uint64_t time;
        int spot_ask;  // zero means no SPOT update
    };
    std::vector<ExpectedTick> ticks{{named, 101}};
    if (fixed || !simultaneous) ticks.push_back({named + 2 * ms, simultaneous ? 0 : 110});
    ticks.push_back({arrival, simultaneous ? 110 : 0});
    ticks.push_back({last, 111});
    ticks.push_back({last + 3 * ms, 0});
    if (kJournalTs < named) ticks.insert(ticks.begin(), {kJournalTs, 0});
    if (kJournalTs > last) ticks.insert(ticks.end() - 1, {kJournalTs, 0});
    for (const auto [now, spot_ask] : ticks) {
        SCOPED_TRACE(now);
        ASSERT_TRUE(RecvMessage(out, type, payload));
        ASSERT_EQ(type, BusMsgType::Tick);
        BusTick tick;
        ASSERT_TRUE(DecodeBusTick(payload.data(), payload.size(), tick));
        EXPECT_EQ(tick.pop_ts_ns, now);
        EXPECT_EQ(tick.market_drain, now > final_market);
        ASSERT_EQ(tick.slots.size(), 1u);
        const auto& slot = tick.slots[0];
        if (now <= final_market) {
            bool saw_journal = false;
            std::int64_t ask = 0;
            const auto check_books = [&](const auto& batch) {
                for (std::uint32_t i = 0; i < batch.n_books; ++i) {
                    const auto& book = batch.books.at(i);
                    ASSERT_EQ(book.asks.size(), 1u);
                    if (book.component_id == "SPOT") {
                        EXPECT_EQ(ask, 0);
                        ask = book.asks[0].price.whole;
                    } else {
                        EXPECT_FALSE(saw_journal);
                        EXPECT_EQ(book.component_id, "SILZ5");
                        EXPECT_EQ(book.asks[0].price.whole, 54);
                        EXPECT_EQ(book.asks[0].price.frac, 10);
                        saw_journal = true;
                    }
                }
            };
            check_books(tick);
            check_books(slot);
            EXPECT_EQ(ask, spot_ask);
            EXPECT_EQ(saw_journal, now == kJournalTs);
        }
        if (now == arrival || now > final_market) {
            ASSERT_EQ(slot.trades.size(), 1u);
            EXPECT_EQ(slot.trades[0].client_order_id, now == arrival ? 1u : 2u);
            EXPECT_EQ(slot.trades[0].exec_type, now == arrival ? transport::BusExecType::Cancel
                                                               : transport::BusExecType::Fill);
        } else {
            EXPECT_TRUE(slot.trades.empty());
        }
        if (now == named || now == last) {
            BusOrderBatch batch;
            batch.orders.push_back(BusOrder{
                .slot_id = 1, .client_order_id = now == named ? 1u : 2u,
                .component_id = "SPOT", .side = BusSide::Buy,
                .price = BusPrice{.whole = spot_ask},
                .qty = 1, .tif = BusTimeInForce::Ioc});
            ASSERT_TRUE(in.TrySend(BusMsgType::OrderBatch, EncodeBusOrderBatch(batch)));
            ASSERT_TRUE(RecvMessage(out, type, payload));
            ASSERT_EQ(type, BusMsgType::OrdersAck);
            BusOrdersAck response;
            ASSERT_TRUE(DecodeBusOrdersAck(payload.data(), payload.size(), response));
            ASSERT_EQ(response.status, AckStatus::Ok);
            EXPECT_EQ(response.message == "market_eof=true", now == final_market);
        }
        ASSERT_TRUE(in.TrySend(BusMsgType::Advance, EncodeBusAdvance()));
    }
    ASSERT_TRUE(RecvMessage(out, type, payload));
    EXPECT_EQ(type, BusMsgType::End);
    SessionEnded ended;
    ASSERT_TRUE(WaitSessionEnded(conn, ended));
    EXPECT_EQ(ended.status, SessionEndStatus::Ok);
    ASSERT_TRUE(in.TrySend(BusMsgType::Close, EncodeBusClose()));
}

INSTANTIATE_TEST_SUITE_P(NamedFirstTiedJournalFirst, MixedOpen,
                         ::testing::Combine(::testing::Values(-6, -3, -2, 0, 2), ::testing::Bool()));

// Real FeatherJournal -> session scheduler -> wire tick, with no intervening rows.
TEST(PopulationSession, JournalDeliversArrivalAndCancelBetweenSnapshots) {
    for (const std::int64_t step : {-1LL, 10'000'000LL}) {
        SCOPED_TRACE(step);
        const std::string path = TempSockPath();
        auto listener = UdsListener::Bind(path);
        QueueRegistry registry;
        FinishSessionStatus status = FinishSessionStatus::Failed;
        SessionEnded ended;
        std::thread server([&] {
            const int raw = listener.AcceptTimeout(5000);
            if (raw < 0) return;
            UdsConn conn(raw);
            if (ServeCreateQueues(conn, registry).status != AckStatus::Ok) return;
            SessionConfig cfg;
            cfg.population_id = "journal-scheduler";
            cfg.drain_timeout_ms = 2'000;
            PopulationSession session(conn, registry, std::move(cfg));
            status = session.Run();
        });
        std::thread client([&] {
            const int raw = UdsConnect(path);
            ASSERT_GE(raw, 0);
            UdsConn conn(raw);
            const auto ack = RequestCreateQueues(conn, CreateQueues{.population_id = "journal-scheduler"});
            ASSERT_EQ(ack.status, AckStatus::Ok);
            SpscBus out(registry.FindOut(ack.out_queue));
            SpscBus in(registry.FindIn(ack.in_queue));
            auto open = MakeTestOpen("journal-scheduler", 1);
            open.step_ns = step;
            open.slots[0].delta_ns = 1'000'000;
            open.components[0].sec_code = "*";
            open.components[0].tick_size = "0.001";
            open.components[0].dataset_path = std::string(CMF_TESTDATA_DIR) +
                "/dataset/bbo_1m/20250101/GLBX-TEST";
            ASSERT_TRUE(in.TrySend(BusMsgType::Open, EncodeBusOpen(open)));
            BusMsgType type{};
            std::vector<std::uint8_t> payload;
            ASSERT_TRUE(RecvMessage(out, type, payload));
            ASSERT_EQ(type, BusMsgType::OpenAck);
            ASSERT_TRUE(RecvMessage(out, type, payload));
            ASSERT_EQ(type, BusMsgType::Tick);
            BusTick first;
            ASSERT_TRUE(DecodeBusTick(payload.data(), payload.size(), first));
            const auto start = first.pop_ts_ns;
            BusOrderBatch batch;
            batch.orders.push_back(BusOrder{
                .slot_id = 1, .client_order_id = 1, .component_id = "MGCZ5",
                .side = BusSide::Buy, .price = BusPrice{.whole = 4230, .frac = 300},
                .qty = 2, .tif = BusTimeInForce::Day});
            ASSERT_TRUE(in.TrySend(BusMsgType::OrderBatch, EncodeBusOrderBatch(batch)));
            ASSERT_TRUE(RecvMessage(out, type, payload));
            ASSERT_EQ(type, BusMsgType::OrdersAck);
            BusOrdersAck orders_ack;
            ASSERT_TRUE(DecodeBusOrdersAck(payload.data(), payload.size(), orders_ack));
            ASSERT_EQ(orders_ack.status, AckStatus::Ok);
            ASSERT_TRUE(in.TrySend(BusMsgType::Advance, EncodeBusAdvance()));
            ASSERT_TRUE(RecvMessage(out, type, payload));
            ASSERT_EQ(type, BusMsgType::Tick);
            BusTick arrival;
            ASSERT_TRUE(DecodeBusTick(payload.data(), payload.size(), arrival));
            EXPECT_EQ(arrival.pop_ts_ns, start + 1'000'000);
            ASSERT_EQ(arrival.slots[0].trades.size(), 1u);
            EXPECT_EQ(arrival.slots[0].trades[0].qty, 1u);
            EXPECT_EQ(arrival.slots[0].trades[0].leaves, 1u);
            batch.orders.clear();
            batch.cancels.push_back({.slot_id = 1, .client_order_id = 1});
            ASSERT_TRUE(in.TrySend(BusMsgType::OrderBatch, EncodeBusOrderBatch(batch)));
            ASSERT_TRUE(RecvMessage(out, type, payload));
            ASSERT_EQ(type, BusMsgType::OrdersAck);
            ASSERT_TRUE(DecodeBusOrdersAck(payload.data(), payload.size(), orders_ack));
            ASSERT_EQ(orders_ack.status, AckStatus::Ok);
            ASSERT_TRUE(in.TrySend(BusMsgType::Advance, EncodeBusAdvance()));
            ASSERT_TRUE(RecvMessage(out, type, payload));
            ASSERT_EQ(type, BusMsgType::Tick);
            BusTick cancel;
            ASSERT_TRUE(DecodeBusTick(payload.data(), payload.size(), cancel));
            EXPECT_EQ(cancel.pop_ts_ns, start + 2'000'000);
            ASSERT_EQ(cancel.slots[0].trades.size(), 1u);
            EXPECT_EQ(cancel.slots[0].trades[0].exec_type, transport::BusExecType::Cancel);
            ASSERT_TRUE(in.TrySend(BusMsgType::Close, EncodeBusClose()));
            ASSERT_TRUE(WaitSessionEnded(conn, ended));
        });
        server.join();
        client.join();
        EXPECT_EQ(status, FinishSessionStatus::ClosedByClient);
        EXPECT_EQ(ended.status, SessionEndStatus::Ok);
        EXPECT_EQ(registry.size(), 0u);
    }
}
