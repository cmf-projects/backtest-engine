#include "population/slot_orders.hpp"

#include "population/match.hpp"
#include "population/price_ticks.hpp"

#include <algorithm>

namespace population {
namespace {

void PushCancel(WorkingOrder& working, std::vector<Trade>& trades) {
    Trade cancel;
    cancel.client_order_id = working.client_order_id;
    cancel.exec_type = ExecType::Cancel;
    cancel.component_id = working.component_id;
    cancel.leaves = 0;
    trades.push_back(std::move(cancel));
    working.leaves = 0;
}

}  // namespace

OrderResult SlotOrders::Accept(WorkingOrder order) {
    if (FindLive(order.client_order_id) != nullptr) {
        return OrderResult::DuplicateOrderId;
    }
    orders_.push_back(std::move(order));
    return OrderResult::Ok;
}

void SlotOrders::NoteAcceptedOid(std::uint64_t client_order_id) noexcept {
    if (client_order_id > last_accepted_oid_) {
        last_accepted_oid_ = client_order_id;
    }
}

OrderResult SlotOrders::NoteCancel(std::uint64_t client_order_id, std::uint32_t stamp) {
    for (WorkingOrder& order : orders_) {
        if (order.client_order_id == client_order_id && order.leaves > 0) {
            if (order.cancel_effective_ts_ns != 0 || order.cancel_stamp == stamp) {
                return OrderResult::NoSuchOrder;
            }
            order.cancel_stamp = stamp;
            return OrderResult::Ok;
        }
    }
    return OrderResult::NoSuchOrder;
}

void SlotOrders::ClearCancelStamps() noexcept {
    for (WorkingOrder& order : orders_) {
        order.cancel_stamp = 0;
    }
}

OrderResult SlotOrders::ScheduleCancel(std::uint64_t client_order_id,
                                       std::uint64_t effective_ts_ns) {
    for (WorkingOrder& order : orders_) {
        if (order.client_order_id == client_order_id && order.leaves > 0) {
            if (order.cancel_effective_ts_ns != 0) {
                return OrderResult::NoSuchOrder;
            }
            order.cancel_effective_ts_ns = effective_ts_ns;
            return OrderResult::Ok;
        }
    }
    return OrderResult::NoSuchOrder;
}

std::optional<std::uint64_t> SlotOrders::NextArrivalAfter(std::uint64_t now_ns) const {
    std::optional<std::uint64_t> next;
    auto consider = [&](std::uint64_t ts) {
        if (ts > now_ns && (!next || ts < *next)) {
            next = ts;
        }
    };
    for (const WorkingOrder& order : orders_) {
        if (order.leaves == 0) {
            continue;
        }
        if (!order.rested) {
            consider(order.effective_ts_ns);
        }
        consider(order.cancel_effective_ts_ns);
    }
    return next;
}

void SlotOrders::CancelComponent(const std::string& component_id, std::vector<Trade>& trades) {
    for (WorkingOrder& order : orders_) {
        if (order.leaves && order.component_id == component_id) {
            PushCancel(order, trades);
        }
    }
    Reap();
}

void SlotOrders::MatchDue(std::uint64_t pop_ts_ns, std::vector<Level>& bids,
                          std::vector<Level>& asks, double tick_size, ImpactState* impact,
                          const std::string& component_id, std::vector<Trade>& trades,
                          SnapshotEvent& previous, const SnapshotEvent& current,
                          PassiveFillModel model) {
    const bool new_snapshot = previous.ts_ns != current.ts_ns;
    bool has_resting = false;
    bool bids_ready = false;
    bool asks_ready = false;
    for (WorkingOrder& working : orders_) {
        if (working.leaves == 0 || working.component_id != component_id) {
            continue;
        }
        // Clock jumped past the cancel's arrival: the order is already dead.
        if (working.cancel_effective_ts_ns != 0 &&
            working.cancel_effective_ts_ns < pop_ts_ns) {
            PushCancel(working, trades);
            continue;
        }
        if (working.effective_ts_ns > pop_ts_ns) {
            continue;
        }
        // An arrival-only tick is not another market observation. Do not refill
        // resting orders from an unchanged snapshot (including another symbol's tick).
        if (working.rested && !new_snapshot) {
            if (working.cancel_effective_ts_ns != 0 &&
                working.cancel_effective_ts_ns <= pop_ts_ns) {
                PushCancel(working, trades);
            }
            continue;
        }

        std::vector<Level>& opposite = (working.side == Side::Buy) ? asks : bids;

        if (working.tif == TimeInForce::Fok) {
            if (!CanFullyFill(working.side, working.price_ticks, working.leaves, opposite,
                             tick_size)) {
                Trade cancel;
                cancel.client_order_id = working.client_order_id;
                cancel.exec_type = ExecType::Cancel;
                cancel.component_id = working.component_id;
                cancel.leaves = 0;
                trades.push_back(std::move(cancel));
                working.leaves = 0;
                continue;
            }
        }

        const bool passive = working.rested;
        std::vector<Level>* budget = nullptr;
        if (passive && model == PassiveFillModel::VisibleIncrease) {
            const bool buy = working.side == Side::Buy;
            budget = buy ? &passive_asks_ : &passive_bids_;
            bool& ready = buy ? asks_ready : bids_ready;
            if (!ready) {
                VisibleIncreases(buy ? previous.asks : previous.bids,
                                 buy ? current.asks : current.bids, !buy, tick_size, *budget);
                ready = true;
            }
        }
        const std::size_t trades_before = trades.size();
        MatchOne(working, opposite, tick_size, trades, budget);
        // Passive fills consume this event's budget, not future file liquidity.
        if (impact != nullptr && !passive) {
            for (std::size_t i = trades_before; i < trades.size(); ++i) {
                if (trades[i].exec_type != ExecType::Fill) {
                    continue;
                }
                impact->OnFill(working.side, PriceToTicks(trades[i].price, tick_size),
                               trades[i].qty, pop_ts_ns);
            }
        }
        if (working.tif == TimeInForce::Ioc && working.leaves > 0) {
            PushCancel(working, trades);
        }
        // pop_ts == cancel arrival: this tick's book still trades, then the rest goes.
        if (working.leaves > 0 && working.cancel_effective_ts_ns != 0 &&
            working.cancel_effective_ts_ns <= pop_ts_ns) {
            PushCancel(working, trades);
        }
        if (working.leaves > 0) {
            working.rested = true;
            has_resting = true;
        }
    }

    // Save the baseline only after all orders have shared this observation.
    // An order resting for the first time also needs a baseline for the next tick.
    if (new_snapshot && has_resting) {
        previous.ts_ns = current.ts_ns;
        if (model == PassiveFillModel::VisibleIncrease) {
            previous.bids = current.bids;
            previous.asks = current.asks;
        }
    }
    Reap();
}

std::size_t SlotOrders::LiveCount() const {
    return static_cast<std::size_t>(
        std::count_if(orders_.begin(), orders_.end(),
                      [](const WorkingOrder& o) { return o.leaves > 0; }));
}

const WorkingOrder* SlotOrders::FindLive(std::uint64_t client_order_id) const {
    for (const WorkingOrder& order : orders_) {
        if (order.client_order_id == client_order_id && order.leaves > 0) {
            return &order;
        }
    }
    return nullptr;
}

void SlotOrders::Reap() {
    orders_.erase(std::remove_if(orders_.begin(), orders_.end(),
                                 [](const WorkingOrder& o) { return o.leaves == 0; }),
                  orders_.end());
}

}  // namespace population
