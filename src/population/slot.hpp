#pragma once

#include <cstdint>
#include <string>
#include <vector>

namespace population {

// FullCross is retained for in-process comparisons with the original model.
enum class PassiveFillModel { VisibleIncrease, FullCross };

// SlotConfig from Open. Immutable for the run after Open.
struct SlotConfig {
    std::uint32_t slot_id = 0;
    std::uint64_t md_lag_ns = 0;
    std::uint64_t delta_ns = 0;      // MUST be >= 1
    double impact_lambda = 0.0;      // Open rejects <= 0; 0 here is impact off for in-process tests
    PassiveFillModel passive_fill = PassiveFillModel::VisibleIncrease;
};

// Throws std::invalid_argument on Δ == 0 or duplicate slot_id.
void ValidateSlots(const std::vector<SlotConfig>& slots);

}  // namespace population
