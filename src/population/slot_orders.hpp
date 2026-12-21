#pragma once

#include "population/impact.hpp"
#include "population/order.hpp"
#include "population/slot.hpp"
#include "population/types.hpp"

#include <cstdint>
#include <optional>
#include <vector>

namespace population {

// Per-slot working book + due match against a private file-book copy.
class SlotOrders {
public:
    [[nodiscard]] OrderResult Accept(WorkingOrder order);

    // Remember a cancel. The order stays live until MatchDue reaches `effective_ts_ns`.
    [[nodiscard]] OrderResult ScheduleCancel(std::uint64_t client_order_id,
                                             std::uint64_t effective_ts_ns);

    // Highest client_order_id applied on this slot. 0 until the first applied order.
    [[nodiscard]] std::uint64_t last_accepted_oid() const noexcept { return last_accepted_oid_; }
    void NoteAcceptedOid(std::uint64_t client_order_id) noexcept;

    // First cancel of a live id in this stamp is Ok and marks the order.
    // A repeat with the same stamp, or a cancel already waiting on Δ, is NoSuchOrder.
    [[nodiscard]] OrderResult NoteCancel(std::uint64_t client_order_id, std::uint32_t stamp);
    void ClearCancelStamps() noexcept;

    [[nodiscard]] std::optional<std::uint64_t> NextArrivalAfter(std::uint64_t now_ns) const;

    void CancelComponent(const std::string& component_id, std::vector<Trade>& trades);

    // Match orders with effective_ts <= pop_ts_ns against mutable level copies
    // (already effective if caller applied impact). Does not mutate FileBook.
    // Only orders with matching `component_id` are considered.
    // Appends fills/cancels into `trades`. Fills update `impact` when non-null.
    // Without a new component snapshot, only arrivals/cancels are processed.
    // Retains the current file book in previous if orders remain resting.
    void MatchDue(std::uint64_t pop_ts_ns, std::vector<Level>& bids, std::vector<Level>& asks,
                  double tick_size, ImpactState* impact, const std::string& component_id,
                  std::vector<Trade>& trades, SnapshotEvent& previous,
                  const SnapshotEvent& current, PassiveFillModel model);

    [[nodiscard]] std::size_t LiveCount() const;
    [[nodiscard]] const std::vector<WorkingOrder>& orders() const noexcept { return orders_; }

    [[nodiscard]] const WorkingOrder* FindLive(std::uint64_t client_order_id) const;

private:
    void Reap();

    std::vector<WorkingOrder> orders_;
    // Reused per component. Only built when a resting order needs that side.
    std::vector<Level> passive_bids_;
    std::vector<Level> passive_asks_;
    std::uint64_t last_accepted_oid_ = 0;
};

}  // namespace population
