#pragma once

#include "population/order.hpp"
#include "population/types.hpp"

#include <cstdint>
#include <string>
#include <vector>

namespace population {

// In-memory Tick (population ↔ transport map).
//
// Cadence:
// - `Tick.books`: one shared keyframe per component on the first tick,
//   when every slot still sees that same snap.
// - Later ticks: per-slot Diff of the slot's own view against the book it
//   was seeded with. A side longer than 64 rows is a per-slot Keyframe.
// - With source_snapshot_keyframes, every newly visible source snapshot
//   produces a Keyframe. Only changes to the same source view use Diff.
// - source_ts_ns is the visible tape snapshot time, including for patches
//   caused only by impact or recovery. Delivery time is TickView::pop_ts_ns.

enum class BookPatchKind {
    Keyframe,
    Diff,
};

struct SharedBookView {
    std::string component_id;
    BookPatchKind kind = BookPatchKind::Keyframe;
    std::vector<Level> bids;
    std::vector<Level> asks;
    std::uint64_t source_ts_ns = 0;
};

// Per-component book update inside one strategy's SlotTick.
struct SlotBookUpdateView {
    std::string component_id;
    BookPatchKind kind = BookPatchKind::Diff;
    std::vector<Level> bids;
    std::vector<Level> asks;
    std::uint64_t source_ts_ns = 0;
};

struct SlotTickView {
    std::uint32_t slot_id = 0;
    // Live prefix is books[0, n_books). Entries past n_books stay allocated.
    std::uint32_t n_books = 0;
    std::vector<SlotBookUpdateView> books;
    std::vector<Trade> trades;  // fills/cancels from due match at this pop_ts
    bool observe = true;  // run this slot even when a common tick has no patches
};

struct TickView {
    std::uint64_t pop_ts_ns = 0;
    std::vector<SharedBookView> books;  // shared seed when levels and any requested source times agree
    std::vector<SlotTickView> slots;
};

}  // namespace population
