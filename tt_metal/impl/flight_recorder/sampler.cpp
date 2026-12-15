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
    decisions_[replay % HISTORY].store(
        count < ALWAYS_READ || count % period == place(count / period, period), std::memory_order_relaxed);
    return replay;
}

bool ReplaySampler::sampled(uint32_t replay) const {
    return decisions_[replay % HISTORY].load(std::memory_order_relaxed);
}

void ReplaySampler::set_period(size_t chip, uint32_t period) {
    std::scoped_lock lock(mutex_);
    periods_[chip] = period;
    period_ = *std::max_element(periods_.begin(), periods_.end());
}

}  // namespace tt::tt_metal::flight_recorder
