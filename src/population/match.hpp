#pragma once

#include "population/order.hpp"
#include "population/price_ticks.hpp"
#include "population/types.hpp"

#include <cstdint>
#include <vector>

namespace population {

// Positive changes by price on one side of the file book. Both sides are
// best-first with one entry per tick, as normalized by Component::SetSnapshot.
void VisibleIncreases(const std::vector<Level>& before, const std::vector<Level>& after,
                      bool descending, double tick_size, std::vector<Level>& out);

// Arrivals walk the shared effective copy at market prices. Resting orders
// execute at their limit, constrained by that copy and the slot's remaining
// visible increases. A null budget for resting orders means legacy FullCross.
// Caller handles IOC leftover / FOK pre-check.
void MatchOne(WorkingOrder& working, std::vector<Level>& opposite, double tick_size,
              std::vector<Trade>& trades, std::vector<Level>* passive_budget);

// True if opposite liquidity that crosses can cover qty (does not mutate).
[[nodiscard]] bool CanFullyFill(Side side, long long price_ticks, std::uint64_t qty,
                                const std::vector<Level>& opposite, double tick_size);

}  // namespace population


