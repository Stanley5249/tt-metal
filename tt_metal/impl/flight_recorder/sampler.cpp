// SPDX-FileCopyrightText: © 2026 Tenstorrent AI ULC
//
// SPDX-License-Identifier: Apache-2.0

#include "impl/flight_recorder/sampler.hpp"

#include <algorithm>

namespace tt::tt_metal::flight_recorder {

void ReplaySampler::reset(size_t chips) {
    std::scoped_lock lock(mutex_);
    submitted_ = 0;
    counts_.clear();
    periods_.assign(chips, 1);
    period_ = 1;
}

uint64_t ReplaySampler::submit(uint64_t trace) {
    std::scoped_lock lock(mutex_);
    const uint64_t replay = ++submitted_;
    const uint32_t count = counts_[trace]++;
    const uint32_t period = period_;
    const bool first = count < FIRST_REPLAYS;
    const bool sampled = count % period == place(count / period, period);
    Slot& slot = decisions_[replay % HISTORY];
    slot.trace.store(trace, std::memory_order_relaxed);
    // A replay that the period chooses counts as sampled also among the first ones, so the samples stay random.
    slot.reason.store(
        sampled ? ReadReason::Sampled
        : first ? ReadReason::First
                : ReadReason::Skipped,
        std::memory_order_relaxed);
    return replay;
}

ReplaySampler::Decision ReplaySampler::decision(uint32_t replay) const {
    const Slot& slot = decisions_[replay % HISTORY];
    return {slot.trace.load(std::memory_order_relaxed), slot.reason.load(std::memory_order_relaxed)};
}

void ReplaySampler::set_period(size_t chip, uint32_t period) {
    std::scoped_lock lock(mutex_);
    periods_[chip] = period;
    period_ = *std::max_element(periods_.begin(), periods_.end());
}

}  // namespace tt::tt_metal::flight_recorder
