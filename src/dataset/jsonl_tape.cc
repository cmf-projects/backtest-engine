#include "dataset/jsonl_tape.hpp"

#include "population/snapshot_assign.hpp"
#include "population/types.hpp"

#include <nlohmann/json.hpp>

#include <charconv>
#include <cmath>
#include <stdexcept>
#include <string_view>
#include <type_traits>
#include <utility>

namespace dataset {
namespace {

using population::kMaxLevelsPerSide;
using population::Level;
using population::SnapshotEvent;

using Json = nlohmann::json;

void SkipSpace(std::string_view& row) {
    while (!row.empty() && (row.front() == ' ' || row.front() == '\t' || row.front() == '\r')) {
        row.remove_prefix(1);
    }
}

// Common layout emitted by mbo_to_snapshots.py and gen_noise_tapes.py. Read it
// directly into the reusable buffers. Any other layout falls back to JSON below.
bool Take(std::string_view& row, std::string_view token) {
    SkipSpace(row);
    if (!row.starts_with(token)) {
        return false;
    }
    row.remove_prefix(token.size());
    return true;
}

bool TakeKey(std::string_view& row, std::string_view key) {
    return Take(row, key) && Take(row, ":");
}

template <typename T>
bool TakeNumber(std::string_view& row, T& value) {
    SkipSpace(row);
    auto digits = row;
    if (digits.starts_with('-')) {
        digits.remove_prefix(1);
    }
    if (digits.empty() || digits.front() < '0' || digits.front() > '9' ||
        (digits.front() == '0' && digits.size() > 1 && digits[1] >= '0' && digits[1] <= '9')) {
        return false;
    }
    const char* end = row.data() + row.size();
    // Exponents are uncommon in the generated data. Leave them to the full
    // parser, which also rejects incomplete fractions such as 1.e3.
    std::from_chars_result parsed;
    if constexpr (std::is_floating_point_v<T>) {
        parsed = std::from_chars(row.data(), end, value, std::chars_format::fixed);
    } else {
        parsed = std::from_chars(row.data(), end, value);
    }
    if (parsed.ec != std::errc{} || parsed.ptr[-1] == '.') {
        return false;
    }
    row.remove_prefix(parsed.ptr - row.data());
    return true;
}

bool TakeSymbol(std::string_view& row, std::string& symbol) {
    if (!Take(row, "\"")) {
        return false;
    }
    for (std::size_t i = 0; i < row.size(); ++i) {
        if (row[i] == '"') {
            symbol.assign(row.substr(0, i));
            row.remove_prefix(i + 1);
            return true;
        }
        const auto byte = static_cast<unsigned char>(row[i]);
        if (byte == '\\' || byte < 0x20 || byte >= 0x80) {
            return false;
        }
    }
    return false;
}

bool TakeLevels(std::string_view& row, std::vector<Level>& levels) {
    levels.clear();
    if (!Take(row, "[")) {
        return false;
    }
    if (Take(row, "]")) {
        return true;
    }
    do {
        Level level;
        if (!Take(row, "{") || !TakeKey(row, "\"price\"") || !TakeNumber(row, level.price) ||
            !Take(row, ",") || !TakeKey(row, "\"qty\"") || !TakeNumber(row, level.qty) ||
            !Take(row, "}")) {
            return false;
        }
        if (levels.size() < kMaxLevelsPerSide) {
            levels.push_back(level);
        }
    } while (Take(row, ","));
    return Take(row, "]");
}

bool TakeSnapshot(std::string_view row, SnapshotEvent& event) {
    if (!Take(row, "{") || !TakeKey(row, "\"seq\"") || !TakeNumber(row, event.seq) ||
        !Take(row, ",") || !TakeKey(row, "\"ts_ns\"") || !TakeNumber(row, event.ts_ns) ||
        !Take(row, ",") || !TakeKey(row, "\"symbol\"") || !TakeSymbol(row, event.symbol) ||
        !Take(row, ",") || !TakeKey(row, "\"bids\"") || !TakeLevels(row, event.bids) ||
        !Take(row, ",") || !TakeKey(row, "\"asks\"") || !TakeLevels(row, event.asks) ||
        !Take(row, "}")) {
        return false;
    }
    SkipSpace(row);
    return row.empty();
}

std::uint64_t UnsignedField(const Json& object, const char* field) {
    const auto it = object.find(field);
    if (it == object.end()) {
        throw std::runtime_error(std::string(field) + " is missing");
    }
    if (!it->is_number_unsigned()) {
        throw std::runtime_error(std::string(field) + " must be an unsigned integer");
    }
    return it->get<std::uint64_t>();
}

std::uint64_t ReadQuantity(const Json& entry) {
    const auto qty = entry.find("qty");
    if (qty != entry.end() && qty->is_number_float()) {
        // Python producers may serialize whole lots as 10.0. Above the safe
        // integer range require integer notation to avoid rounding a large size.
        const auto value = qty->get<double>();
        if (value >= 0 && value < 0x1p53 && std::trunc(value) == value) {
            return static_cast<std::uint64_t>(value);
        }
    }
    return UnsignedField(entry, "qty");
}

void ReadLevels(const Json& object, const char* side, std::vector<Level>& levels) {
    levels.clear();
    const auto array = object.find(side);
    if (array == object.end()) {
        return;
    }
    if (!array->is_array()) {
        throw std::runtime_error(std::string(side) + " must be an array");
    }
    for (const auto& entry : *array) {
        if (levels.size() == kMaxLevelsPerSide) {
            break;
        }
        try {
            const auto price = entry.find("price");
            if (price == entry.end() || !price->is_number()) {
                throw std::runtime_error("price must be a number");
            }
            levels.push_back({price->get<double>(), ReadQuantity(entry)});
        } catch (const std::runtime_error& e) {
            throw std::runtime_error(std::string(side) + "[" + std::to_string(levels.size()) +
                                     "]." + e.what());
        }
    }
}

void ParseSnapshotLineInto(std::string_view line, SnapshotEvent& event) {
    if (TakeSnapshot(line, event)) {
        return;
    }
    const auto object = Json::parse(line);
    if (!object.is_object()) {
        throw std::runtime_error("expected a snapshot object");
    }
    event.seq = UnsignedField(object, "seq");
    event.ts_ns = UnsignedField(object, "ts_ns");
    event.symbol.clear();
    if (const auto symbol = object.find("symbol"); symbol != object.end()) {
        if (!symbol->is_string()) {
            throw std::runtime_error("symbol must be a string");
        }
        event.symbol.assign(symbol->get_ref<const std::string&>());
    }
    ReadLevels(object, "bids", event.bids);
    ReadLevels(object, "asks", event.asks);
}

}  // namespace

JsonlTape::JsonlTape(std::string path, std::string only_symbol)
    : path_(std::move(path))
    , only_symbol_(std::move(only_symbol))
    , file_(path_) {
    if (!file_) {
        throw std::runtime_error("cannot open dataset: " + path_);
    }
    line_.reserve(512);
    parse_event_.bids.reserve(kMaxLevelsPerSide);
    parse_event_.asks.reserve(kMaxLevelsPerSide);
    pending_.bids.reserve(kMaxLevelsPerSide);
    pending_.asks.reserve(kMaxLevelsPerSide);
    if (!ReadOneInto(pending_)) {
        throw std::runtime_error(only_symbol_.empty()
                                     ? ("dataset is empty: " + path_)
                                     : ("dataset has no rows for symbol: " + only_symbol_));
    }
    has_pending_ = true;
}

std::uint64_t JsonlTape::StartTs() const {
    return pending_.ts_ns;
}

const std::string& JsonlTape::FirstSymbol() const {
    return pending_.symbol;
}

bool JsonlTape::NextInto(SnapshotEvent& out) {
    if (has_pending_) {
        population::AssignSnapshot(out, pending_);
        has_pending_ = false;
        return true;
    }
    return ReadOneInto(out);
}

std::optional<SnapshotEvent> JsonlTape::Next() {
    if (!NextInto(pending_)) {
        return std::nullopt;
    }
    SnapshotEvent event;
    event.bids.reserve(kMaxLevelsPerSide);
    event.asks.reserve(kMaxLevelsPerSide);
    population::AssignSnapshot(event, std::move(pending_));
    if (pending_.bids.capacity() < kMaxLevelsPerSide) {
        pending_.bids.reserve(kMaxLevelsPerSide);
    }
    if (pending_.asks.capacity() < kMaxLevelsPerSide) {
        pending_.asks.reserve(kMaxLevelsPerSide);
    }
    return event;
}

bool JsonlTape::ReadOneInto(SnapshotEvent& out) {
    while (std::getline(file_, line_)) {
        ++line_number_;
        std::string_view row = line_;
        SkipSpace(row);
        if (row.empty()) {
            continue;
        }
        try {
            ParseSnapshotLineInto(row, parse_event_);
        } catch (const std::exception& e) {
            throw std::runtime_error("jsonl: " + path_ + " line " + std::to_string(line_number_) +
                                     ": " + e.what());
        }
        if (!only_symbol_.empty() && !parse_event_.symbol.empty() &&
            parse_event_.symbol != only_symbol_) {
            continue;
        }
        // Swap levels into out; parse_event_ keeps a capacitous shell for the next line.
        out.seq = parse_event_.seq;
        out.ts_ns = parse_event_.ts_ns;
        out.symbol.swap(parse_event_.symbol);
        out.bids.swap(parse_event_.bids);
        out.asks.swap(parse_event_.asks);
        parse_event_.seq = 0;
        parse_event_.ts_ns = 0;
        parse_event_.symbol.clear();
        parse_event_.bids.clear();
        parse_event_.asks.clear();
        if (parse_event_.bids.capacity() < kMaxLevelsPerSide) {
            parse_event_.bids.reserve(kMaxLevelsPerSide);
        }
        if (parse_event_.asks.capacity() < kMaxLevelsPerSide) {
            parse_event_.asks.reserve(kMaxLevelsPerSide);
        }
        return true;
    }
    return false;
}

}  // namespace dataset
