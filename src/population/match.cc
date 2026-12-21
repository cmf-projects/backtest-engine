#include "population/match.hpp"

#include <algorithm>
#include <span>

namespace population {
namespace {

// Both sides are sorted best first. Callers visit prices in this same order.
template <typename T>
T* FindLevel(std::span<T>& levels, long long price, bool descending, double tick_size) {
    while (!levels.empty()) {
        const auto current = PriceToTicks(levels.front().price, tick_size);
        if (current == price) {
            return &levels.front();
        }
        if (descending ? current < price : current > price) {
            break;
        }
        levels = levels.subspan(1);
    }
    return nullptr;
}

}  // namespace

bool CanFullyFill(Side side, long long price_ticks, std::uint64_t qty,
                  const std::vector<Level>& opposite, double tick_size) {
    std::uint64_t need = qty;
    for (const Level& level : opposite) {
        if (need == 0) {
            break;
        }
        if (level.qty == 0) {
            continue;
        }
        const long long level_ticks = PriceToTicks(level.price, tick_size);
        const bool crosses = (side == Side::Buy) ? (price_ticks >= level_ticks)
                                                 : (price_ticks <= level_ticks);
        if (!crosses) {
            break;
        }
        if (level.qty >= need) {
            return true;
        }
        need -= level.qty;
    }
    return need == 0;
}

void VisibleIncreases(const std::vector<Level>& before, const std::vector<Level>& after,
                      bool descending, double tick_size, std::vector<Level>& out) {
    out.clear();
    std::span prior(before);
    for (const Level& level : after) {
        const auto price = PriceToTicks(level.price, tick_size);
        const auto* old = FindLevel(prior, price, descending, tick_size);
        const auto old_qty = old ? old->qty : 0;
        if (level.qty > old_qty) {
            out.push_back({level.price, level.qty - old_qty});
        }
    }
}

void MatchOne(WorkingOrder& working, std::vector<Level>& opposite, double tick_size,
              std::vector<Trade>& trades, std::vector<Level>* passive_budget) {
    if (working.rested) {
        const auto before = working.leaves;
        const bool buy = working.side == Side::Buy;
        std::span<Level> budget;
        if (passive_budget) {
            budget = *passive_budget;
        }
        for (Level& level : opposite) {
            if (working.leaves == 0) {
                break;
            }
            if (level.empty()) {
                continue;
            }
            const auto price = PriceToTicks(level.price, tick_size);
            if (buy ? price > working.price_ticks : price < working.price_ticks) {
                break;
            }
            if (!passive_budget) {
                working.leaves = 0;
                break;
            }
            // Impact may have removed some levels from the effective copy.
            if (auto* added = FindLevel(budget, price, !buy, tick_size)) {
                const auto qty = std::min({working.leaves, level.qty, added->qty});
                working.leaves -= qty;
                level.qty -= qty;
                added->qty -= qty;
            }
        }
        if (before != working.leaves) {
            trades.push_back(Trade{working.client_order_id, ExecType::Fill, working.component_id,
                                   TicksToPrice(working.price_ticks, tick_size),
                                   before - working.leaves, working.leaves});
        }
        return;
    }

    while (working.leaves > 0 && !opposite.empty()) {
        Level& touch = opposite.front();
        if (touch.qty == 0) {
            opposite.erase(opposite.begin());
            continue;
        }

        const long long touch_ticks = PriceToTicks(touch.price, tick_size);
        const bool crosses = (working.side == Side::Buy) ? (working.price_ticks >= touch_ticks)
                                                         : (working.price_ticks <= touch_ticks);
        if (!crosses) {
            break;
        }

        const std::uint64_t qty = std::min(working.leaves, touch.qty);
        working.leaves -= qty;
        touch.qty -= qty;

        Trade fill;
        fill.client_order_id = working.client_order_id;
        fill.exec_type = ExecType::Fill;
        fill.component_id = working.component_id;
        fill.price = static_cast<double>(touch_ticks) * tick_size;
        fill.qty = qty;
        fill.leaves = working.leaves;
        trades.push_back(std::move(fill));

        if (touch.qty == 0) {
            opposite.erase(opposite.begin());
        }
    }
}

}  // namespace population
