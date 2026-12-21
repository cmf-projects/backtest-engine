#include "dataset/feather_tape.hpp"
#include "dataset/make_tape.hpp"

#include <arrow/api.h>
#include <arrow/io/file.h>
#include <arrow/ipc/writer.h>
#include <gtest/gtest.h>

#include <barrier>
#include <cstdint>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <future>
#include <stdexcept>
#include <string>
#include <utility>
#include <vector>

// Fixture: scripts/gen_feather_fixture.py → testdata/dataset/bbo_1m
namespace {

using dataset::FeatherBboTape;
using dataset::FeatherJournal;
using population::SnapshotEvent;
namespace fs = std::filesystem;

const std::string kRoot = std::string(CMF_TESTDATA_DIR) + "/dataset/bbo_1m";
const std::string kDay1 = kRoot + "/20250101/GLBX-TEST";  // LZ4
const std::string kDay3 = kRoot + "/20250103/GLBX-TEST";  // uncompressed

constexpr std::uint64_t kMinute = 60'000'000'000ULL;
constexpr std::uint64_t kDay = 86'400'000'000'000ULL;
constexpr std::uint64_t kT0 = 1'735'689'600'000'000'000ULL;

std::vector<SnapshotEvent> Drain(population::Tape& tape) {
    std::vector<SnapshotEvent> out;
    while (auto ev = tape.Next()) {
        out.push_back(std::move(*ev));
    }
    return out;
}

TEST(FeatherBboTape, OnePartKeepsOnlySymbol) {
    FeatherBboTape tape(kDay1 + "/part-00000.feather", "MGCZ5");
    EXPECT_EQ(tape.StartTs(), kT0 + kMinute);
    EXPECT_EQ(tape.FirstSymbol(), "MGCZ5");

    const auto events = Drain(tape);
    ASSERT_EQ(events.size(), 2u);

    EXPECT_EQ(events[0].seq, 1u);
    EXPECT_EQ(events[0].ts_ns, kT0 + kMinute);
    EXPECT_EQ(events[0].symbol, "MGCZ5");
    ASSERT_EQ(events[0].bids.size(), 1u);
    ASSERT_EQ(events[0].asks.size(), 1u);
    EXPECT_DOUBLE_EQ(events[0].bids[0].price, 4230.1);
    EXPECT_EQ(events[0].bids[0].qty, 3u);
    EXPECT_DOUBLE_EQ(events[0].asks[0].price, 4230.3);
    EXPECT_EQ(events[0].asks[0].qty, 1u);

    // UNDEF ask → empty ask side.
    EXPECT_EQ(events[1].seq, 2u);
    EXPECT_EQ(events[1].ts_ns, kT0 + 2 * kMinute);
    ASSERT_EQ(events[1].bids.size(), 1u);
    EXPECT_DOUBLE_EQ(events[1].bids[0].price, 4230.2);
    EXPECT_TRUE(events[1].asks.empty());
}

TEST(FeatherBboTape, ReadsUncompressedPart) {
    FeatherBboTape tape(kDay3 + "/part-00000.feather", "MGCZ5");
    const auto events = Drain(tape);
    ASSERT_EQ(events.size(), 1u);
    EXPECT_EQ(events[0].ts_ns, kT0 + 2 * kDay + kMinute);
    ASSERT_EQ(events[0].asks.size(), 1u);
    EXPECT_DOUBLE_EQ(events[0].asks[0].price, 4240.0);
}

TEST(FeatherBboTape, NegativeSpreadPrices) {
    FeatherBboTape tape(kDay1, "MGCZ5-MGCG6");
    const auto events = Drain(tape);
    ASSERT_EQ(events.size(), 1u);
    EXPECT_DOUBLE_EQ(events[0].bids[0].price, -12.3);
    EXPECT_DOUBLE_EQ(events[0].asks[0].price, -12.1);
}

TEST(FeatherBboTape, RootReplaysDaysInOrderAndSkipsMissing) {
    FeatherBboTape tape(kRoot, "MGCZ5");
    const auto events = Drain(tape);
    // Day 2 has no MGCZ5; day 3 maps it to another instrument_id.
    ASSERT_EQ(events.size(), 3u);
    EXPECT_EQ(events[2].seq, 3u);
    EXPECT_EQ(events[2].ts_ns, kT0 + 2 * kDay + kMinute);
    EXPECT_TRUE(events[2].bids.empty());
    ASSERT_EQ(events[2].asks.size(), 1u);
    EXPECT_DOUBLE_EQ(events[2].asks[0].price, 4240.0);
    EXPECT_EQ(events[2].asks[0].qty, 2u);

    for (std::size_t i = 1; i < events.size(); ++i) {
        EXPECT_LT(events[i - 1].ts_ns, events[i].ts_ns);
    }
}

TEST(FeatherBboTape, NextIntoMatchesNext) {
    FeatherBboTape a(kRoot, "SILZ5");
    FeatherBboTape b(kRoot, "SILZ5");
    SnapshotEvent ev;
    std::size_t n = 0;
    while (a.NextInto(ev)) {
        const auto other = b.Next();
        ASSERT_TRUE(other.has_value());
        EXPECT_EQ(ev.seq, other->seq);
        EXPECT_EQ(ev.ts_ns, other->ts_ns);
        ASSERT_EQ(ev.bids.size(), other->bids.size());
        EXPECT_DOUBLE_EQ(ev.bids[0].price, other->bids[0].price);
        ++n;
    }
    EXPECT_FALSE(b.Next().has_value());
    EXPECT_EQ(n, 4u);
}

TEST(FeatherBboTape, Errors) {
    EXPECT_THROW(FeatherBboTape(kRoot, ""), std::invalid_argument);
    EXPECT_THROW(FeatherBboTape(kRoot, "NOPE"), std::runtime_error);
    EXPECT_THROW(FeatherBboTape(kRoot + "/missing", "MGCZ5"), std::runtime_error);
}

TEST(FeatherBboTape, ListsEverySymbolAndReadsTwoTapes) {
    const auto symbols = dataset::ListFeatherSymbols(kDay1);
    ASSERT_EQ(symbols.size(), 3u);
    EXPECT_EQ(symbols[0], "MGCZ5");
    EXPECT_EQ(symbols[1], "MGCZ5-MGCG6");
    EXPECT_EQ(symbols[2], "SILZ5");

    FeatherBboTape first(kDay1, "MGCZ5");
    FeatherBboTape second(kDay1, "SILZ5");
    EXPECT_EQ(Drain(first).size(), 2u);
    const auto other = Drain(second);
    ASSERT_FALSE(other.empty());
    EXPECT_EQ(other[0].symbol, "SILZ5");
}

// One row per batch so that every advance switches the backing Arrow arrays.
constexpr int kBatches = 64;

arrow::Status WritePart(const fs::path& path, int first) {
    const auto schema = arrow::schema({
        arrow::field("ts_recv", arrow::uint64()), arrow::field("instrument_id", arrow::uint32()),
        arrow::field("bid_px_00", arrow::int64()), arrow::field("ask_px_00", arrow::int64()),
        arrow::field("bid_sz_00", arrow::uint32()), arrow::field("ask_sz_00", arrow::uint32()),
    });
    ARROW_ASSIGN_OR_RAISE(auto file, arrow::io::FileOutputStream::Open(path.string()));
    ARROW_ASSIGN_OR_RAISE(auto writer, arrow::ipc::MakeFileWriter(file, schema));
    for (int ts = first; ts < first + kBatches; ++ts) {
        arrow::ArrayVector columns;
        for (const auto& value : arrow::ScalarVector{
                 arrow::MakeScalar(std::uint64_t(ts)), arrow::MakeScalar(std::uint32_t(1 + ts % 2)),
                 arrow::MakeScalar(std::int64_t(1000 + ts)), arrow::MakeScalar(std::int64_t(1001 + ts)),
                 arrow::MakeScalar(std::uint32_t(3)), arrow::MakeScalar(std::uint32_t(4))}) {
            ARROW_ASSIGN_OR_RAISE(auto column, arrow::MakeArrayFromScalar(*value, 1));
            columns.push_back(std::move(column));
        }
        ARROW_RETURN_NOT_OK(writer->WriteRecordBatch(*arrow::RecordBatch::Make(schema, 1, columns)));
    }
    ARROW_RETURN_NOT_OK(writer->Close());
    return file->Close();
}

class FeatherJournalTest : public ::testing::Test {
protected:
    void SetUp() override {
        char name[] = "/tmp/cmf-feather-XXXXXX";
        ASSERT_NE(::mkdtemp(name), nullptr);
        dir = name;
        WriteManifest(1);
        std::ofstream(dir / "source-metadata.json")
            << R"({"mappings":[{"raw_symbol":"A","intervals":[{"symbol":"1"}]},)"
               R"({"raw_symbol":"B","intervals":[{"symbol":"2"}]}]})";
    }

    void TearDown() override {
        if (!dir.empty()) {
            fs::remove_all(dir);
        }
    }

    void WriteManifest(int scale) {
        std::ofstream(dir / "manifest.json")
            << R"({"schema_name":"databento_bbo_1m","parts":[{"filename":"part.feather"}],)"
            << R"("price_scale":)" << scale << '}';
    }

    void ExpectRows(FeatherJournal& journal, int first) {
        SnapshotEvent row;
        std::string symbol;
        for (int i = 0; i < kBatches; ++i) {
            const int ts = first + i;
            ASSERT_TRUE(journal.Next(symbol, row)) << i;
            EXPECT_EQ(row.seq, i + 1u);
            ASSERT_EQ(row.ts_ns, static_cast<std::uint64_t>(ts));
            EXPECT_EQ(symbol, ts % 2 ? "B" : "A");
            EXPECT_EQ(row.symbol, symbol);
            ASSERT_EQ(row.bids.size(), 1u);
            ASSERT_EQ(row.asks.size(), 1u);
            EXPECT_DOUBLE_EQ(row.bids[0].price, 1000 + ts);
            EXPECT_DOUBLE_EQ(row.asks[0].price, 1001 + ts);
        }
        EXPECT_FALSE(journal.Next(symbol, row));
    }

    fs::path dir;
};

TEST_F(FeatherJournalTest, IndependentJournalsReadSameBatchesConcurrently) {
    ASSERT_TRUE(WritePart(dir / "part.feather", 10).ok());
    FeatherJournal a(dir.string());
    FeatherJournal b(dir.string());
    std::barrier start(2);
    auto other = std::async(std::launch::async, [&] {
        start.arrive_and_wait();
        ExpectRows(b, 10);
    });
    start.arrive_and_wait();
    ExpectRows(a, 10);
    other.get();
}

TEST_F(FeatherJournalTest, NewSessionReadsReplacedPart) {
    ASSERT_TRUE(WritePart(dir / "part.feather", 10).ok());
    {
        FeatherJournal journal(dir.string());
        ExpectRows(journal, 10);
    }
    ASSERT_TRUE(WritePart(dir / "new.feather", 201).ok());
    fs::rename(dir / "new.feather", dir / "part.feather");
    FeatherJournal journal(dir.string());
    ExpectRows(journal, 201);
}

TEST_F(FeatherJournalTest, RetriesAfterMissingPartAppears) {
    FeatherJournal journal(dir.string());
    std::string symbol;
    SnapshotEvent row;
    EXPECT_THROW((void)journal.Next(symbol, row), std::runtime_error);
    ASSERT_TRUE(WritePart(dir / "part.feather", 10).ok());
    ExpectRows(journal, 10);
}

TEST_F(FeatherJournalTest, NamedTapeRefreshesFirstRowAndPriceScale) {
    ASSERT_TRUE(WritePart(dir / "part.feather", 10).ok());
    EXPECT_EQ(FeatherBboTape(dir.string(), "B").StartTs(), 11u);

    ASSERT_TRUE(WritePart(dir / "new.feather", 201).ok());
    fs::rename(dir / "new.feather", dir / "part.feather");
    WriteManifest(10);
    FeatherBboTape tape(dir.string(), "B");
    const auto row = tape.Next();
    ASSERT_TRUE(row);
    EXPECT_EQ(row->ts_ns, 201u);
    ASSERT_EQ(row->bids.size(), 1u);
    EXPECT_DOUBLE_EQ(row->bids[0].price, 120.1);
}

TEST_F(FeatherJournalTest, NamedTapeUsesEachDaysInstrumentMapping) {
    const auto days = dir / "days";
    const auto first = days / "01";
    const auto second = days / "02";
    fs::create_directories(first);
    fs::create_directory(second);
    fs::copy_file(dir / "manifest.json", first / "manifest.json");
    fs::copy_file(dir / "manifest.json", second / "manifest.json");
    fs::copy_file(dir / "source-metadata.json", first / "source-metadata.json");
    // On day two the IDs for A and B are reversed.
    std::ofstream(second / "source-metadata.json")
        << R"({"mappings":[{"raw_symbol":"A","intervals":[{"symbol":"2"}]},)"
           R"({"raw_symbol":"B","intervals":[{"symbol":"1"}]}]})";
    ASSERT_TRUE(WritePart(first / "part.feather", 10).ok());
    ASSERT_TRUE(WritePart(second / "part.feather", 200).ok());

    FeatherBboTape tape(days.string(), "A");
    const auto rows = Drain(tape);
    ASSERT_EQ(rows.size(), kBatches);
    EXPECT_EQ(rows.front().ts_ns, 10u);
    EXPECT_EQ(rows[kBatches / 2].ts_ns, 201u);
    EXPECT_EQ(rows.back().ts_ns, 200u + kBatches - 1);
}

TEST(FeatherBboTape, ReadsDeeperLevels) {
    const std::string path = std::string(CMF_TESTDATA_DIR) + "/dataset/mbp/20260406/XEUR-L2-TEST";
    FeatherBboTape tape(path, "FCEU SI 20260615 PS");
    const auto events = Drain(tape);
    ASSERT_EQ(events.size(), 1u);
    ASSERT_EQ(events[0].bids.size(), 2u);
    EXPECT_DOUBLE_EQ(events[0].bids[0].price, 100.0);
    EXPECT_EQ(events[0].bids[0].qty, 8u);
    EXPECT_DOUBLE_EQ(events[0].bids[1].price, 99.0);
    EXPECT_EQ(events[0].bids[1].qty, 4u);
    ASSERT_EQ(events[0].asks.size(), 2u);
    EXPECT_DOUBLE_EQ(events[0].asks[0].price, 101.0);
    EXPECT_EQ(events[0].asks[0].qty, 2u);
    EXPECT_DOUBLE_EQ(events[0].asks[1].price, 102.0);
    EXPECT_EQ(events[0].asks[1].qty, 1u);
}

TEST(MakeTape, PicksAdapterByPath) {
    const auto feather = dataset::MakeTape(kRoot, "SILZ5");
    EXPECT_EQ(feather->FirstSymbol(), "SILZ5");
    EXPECT_NE(dynamic_cast<FeatherBboTape*>(feather.get()), nullptr);

    const auto jsonl =
        dataset::MakeTape(std::string(CMF_TESTDATA_DIR) + "/population/smoke.jsonl", "");
    EXPECT_EQ(dynamic_cast<FeatherBboTape*>(jsonl.get()), nullptr);
}

}  // namespace
