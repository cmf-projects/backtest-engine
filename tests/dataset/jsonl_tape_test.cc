#include "dataset/jsonl_tape.hpp"

#include <gtest/gtest.h>

#include <cstdlib>
#include <fstream>
#include <stdexcept>
#include <string>
#include <unistd.h>
#include <utility>

namespace {

class JsonlTapeTest : public ::testing::Test {
protected:
    void SetUp() override {
        char name[] = "/tmp/cmf-jsonl-XXXXXX";
        const int fd = ::mkstemp(name);
        ASSERT_GE(fd, 0);
        path = name;
        ::close(fd);
    }

    void TearDown() override {
        if (!path.empty()) {
            ::unlink(path.c_str());
        }
    }

    std::string path;
};

TEST_F(JsonlTapeTest, CompactAndPythonSpacingGiveTheSameSnapshot) {
    std::ofstream(path)
        << R"({"seq":1,"ts_ns":1000000000,"symbol":"SBER","bids":[{"price":100.0,"qty":10}],"asks":[{"price":100.01,"qty":10}]})" << '\n'
        << R"({"seq": 1, "ts_ns": 1000000000, "symbol": "SBER", "bids": [{"price": 100.0, "qty": 10}], "asks": [{"price": 100.01, "qty": 10}]})" << '\n';

    dataset::JsonlTape tape(path);
    population::SnapshotEvent row;
    for (int i = 0; i < 2; ++i) {
        ASSERT_TRUE(tape.NextInto(row));
        EXPECT_EQ(row.seq, 1u);
        EXPECT_EQ(row.ts_ns, 1'000'000'000u);
        EXPECT_EQ(row.symbol, "SBER");
        ASSERT_EQ(row.bids.size(), 1u);
        ASSERT_EQ(row.asks.size(), 1u);
        EXPECT_DOUBLE_EQ(row.bids[0].price, 100.0);
        EXPECT_EQ(row.bids[0].qty, 10u);
        EXPECT_DOUBLE_EQ(row.asks[0].price, 100.01);
        EXPECT_EQ(row.asks[0].qty, 10u);
    }
    EXPECT_FALSE(tape.NextInto(row));
}

TEST_F(JsonlTapeTest, KeepsSymbolSpacesAndFiltersRowsWithWhitespace) {
    std::ofstream(path)
        << " \t\r\n"
        << R"({"seq": 1, "ts_ns": 10, "symbol": "OTHER", "bids": [], "asks": []})" << '\n'
        << "\t{ \"seq\" \t: 2, \"ts_ns\" : 1704783660578329000, \"symbol\" : \"FCEU SI\", "
           "\"bids\" : [ \t{ \"price\" : 100.5 , \"qty\" : 4 } ,\t"
           "{ \"price\" : 100, \"qty\" : 8 } ], \"asks\" : [ ] }\r\n";

    dataset::JsonlTape tape(path, "FCEU SI");
    EXPECT_EQ(tape.FirstSymbol(), "FCEU SI");
    EXPECT_EQ(tape.StartTs(), 1'704'783'660'578'329'000ULL);
    const auto row = tape.Next();
    ASSERT_TRUE(row);
    EXPECT_EQ(row->seq, 2u);
    EXPECT_TRUE(row->asks.empty());
    ASSERT_EQ(row->bids.size(), 2u);
    EXPECT_DOUBLE_EQ(row->bids[0].price, 100.5);
    EXPECT_EQ(row->bids[0].qty, 4u);
    EXPECT_DOUBLE_EQ(row->bids[1].price, 100.0);
    EXPECT_EQ(row->bids[1].qty, 8u);
    EXPECT_FALSE(tape.Next());
}

TEST_F(JsonlTapeTest, AcceptsOtherFieldOrdersAndResetsOptionalFields) {
    std::ofstream(path)
        << R"({"ts_ns":10,"seq":1,"asks":[{"qty":2,"price":1.25e2}],"symbol":"a\"b"})" << '\n'
        << R"({"seq":2,"ts_ns":11})" << '\n';
    dataset::JsonlTape tape(path);
    population::SnapshotEvent row;
    ASSERT_TRUE(tape.NextInto(row));
    EXPECT_EQ(row.symbol, "a\"b");
    ASSERT_EQ(row.asks.size(), 1u);
    EXPECT_DOUBLE_EQ(row.asks[0].price, 125.0);
    EXPECT_EQ(row.asks[0].qty, 2u);
    ASSERT_TRUE(tape.NextInto(row));
    EXPECT_TRUE(row.symbol.empty());
    EXPECT_TRUE(row.asks.empty());
}

TEST_F(JsonlTapeTest, PreservesWholeLotCountsInPythonFloatAndIntegerNotation) {
    std::ofstream(path)
        << R"({"seq":1,"ts_ns":10,"symbol":"SBER","bids":[{"price":100.0,"qty":10.0}],"asks":[]})" << '\n'
        << R"({"seq": 2, "ts_ns": 20, "bids": [{"qty": 9007199254740993, "price": 100}]})" << '\n';
    dataset::JsonlTape tape(path);
    for (const auto qty : {10ULL, 9'007'199'254'740'993ULL}) {
        const auto row = tape.Next();
        ASSERT_TRUE(row);
        ASSERT_EQ(row->bids.size(), 1u);
        EXPECT_EQ(row->bids[0].qty, qty);
    }
}

TEST_F(JsonlTapeTest, PreservesExactWholeLotsWithExponentsAndBoundaryValues) {
    for (const auto& [token, expected] : {
             std::pair{"1.25e+2", 125ULL},
             std::pair{"100.000E-2", 1ULL},
             std::pair{"0e-400", 0ULL},
             std::pair{"9007199254740991.0", 9'007'199'254'740'991ULL},
             std::pair{"18446744073709551615", 18'446'744'073'709'551'615ULL}}) {
        SCOPED_TRACE(token);
        std::ofstream(path) << R"({"ts_ns":10,"seq":1,"asks":[{"qty":)" << token
                            << R"(,"price":1.25}]})";
        dataset::JsonlTape tape(path);
        const auto row = tape.Next();
        ASSERT_TRUE(row);
        ASSERT_EQ(row->asks.size(), 1u);
        EXPECT_EQ(row->asks[0].qty, expected);
        EXPECT_DOUBLE_EQ(row->asks[0].price, 1.25);
    }
}

TEST_F(JsonlTapeTest, RejectsFractionalLotsBeforeRounding) {
    for (const auto* token : {"0.99999999999999999", "1.0000000000000001", "1e-400",
                              "4503599627370496.5", "10000000000000001e-16",
                              "18446744073709551616"}) {
        SCOPED_TRACE(token);
        std::ofstream(path) << R"({"seq":1,"ts_ns":10,"symbol":"C","bids":[{"price":100,"qty":)"
                            << token << R"(}],"asks":[]})";
        try {
            dataset::JsonlTape tape(path);
            FAIL() << "Accepted invalid qty " << token;
        } catch (const std::runtime_error& e) {
            EXPECT_NE(std::string(e.what()).find("bids[0].qty"), std::string::npos) << e.what();
        }
    }
}

TEST_F(JsonlTapeTest, DiagnosesPhysicalLineAndFieldInsteadOfSilentlyTruncating) {
    for (const auto& [input, field] : {
             std::pair{R"({"ts_ns": 100})", "seq"},
             std::pair{R"({"seq": 1, "ts_ns": 1.5})", "ts_ns"},
             std::pair{R"({"seq": 1, "ts_ns": 100, "asks": [{"price": 1, "qty": -2}]})", "asks[0].qty"},
             std::pair{R"({"seq":1,"ts_ns":100,"bids":[{"price":1,"qty":1.5}]})", "bids[0].qty"},
             std::pair{R"({"seq":1,"ts_ns":100,"bids":[{"price":1,"qty":9007199254740992.0}]})", "bids[0].qty"},
             std::pair{R"({"seq":1,"ts_ns":100,"bids":[{"price":1,"qty":1},{"qty":2}]})", "bids[1].price"}}) {
        std::ofstream(path) << R"({"seq":1,"ts_ns":1,"symbol":"OTHER"})" << "\n\n" << input;
        try {
            dataset::JsonlTape tape(path, "SBER");
            FAIL() << "Accepted malformed row " << input;
        } catch (const std::runtime_error& e) {
            const std::string error = e.what();
            EXPECT_NE(error.find(path), std::string::npos) << error;
            EXPECT_NE(error.find("line 3"), std::string::npos) << error;
            EXPECT_NE(error.find(field), std::string::npos) << error;
        }
    }
}

}  // namespace
