// SPDX-FileCopyrightText: © 2026 Tenstorrent AI ULC
//
// SPDX-License-Identifier: Apache-2.0

#pragma once

#include <array>
#include <atomic>
#include <cstdint>
#include <mutex>
#include <unordered_map>
#include <vector>

#include "impl/flight_recorder/stream.hpp"

namespace tt::tt_metal::flight_recorder {

// Decides which trace replays the chips' drain threads read when they cannot read all of them.
//
// The decision falls when the host submits a replay, so every chip reads the same ones. Each trace is counted on its
// own: its first replays are read when the budget allows, and then one at a scattered place in every period. A rarely
// replayed trace is therefore never hidden by a frequent one, and traces that follow each other once per step are read
// in the same step.
class ReplaySampler {
public:
    static constexpr uint32_t FIRST_REPLAYS = 16;  // first replays of a trace, so a rare trace has enough samples
    static constexpr uint32_t HISTORY = 1u << 14;  // decisions kept, far more replays than a chip remembers

    // Starts over with `chips` drain threads and a period of one.
    void reset(size_t chips);

    // Numbers the next replay of `trace` and decides on it. The first number is 1, as on the device.
    uint64_t submit(uint64_t trace);

    struct Decision {
        uint64_t trace = 0;
        ReadReason reason = ReadReason::Skipped;  // Skipped, Sampled or First
    };
    Decision decision(uint32_t replay) const;

    // Says that `chip` keeps up with one replay in `period`, a power of two. The slowest chip counts.
    void set_period(size_t chip, uint32_t period);
    uint32_t period() const { return period_.load(std::memory_order_relaxed); }

    // The place within each block of `period` replays that is read.
    static uint32_t place(uint32_t block, uint32_t period) { return ((block * 0x9E3779B1u) >> 16) % period; }

private:
    std::mutex mutex_;
    uint64_t submitted_ = 0;
    std::unordered_map<uint64_t, uint32_t> counts_;
    std::vector<uint32_t> periods_;
    std::atomic<uint32_t> period_ = 1;
    struct Slot {
        std::atomic<uint64_t> trace;
        std::atomic<ReadReason> reason;
    };
    std::array<Slot, HISTORY> decisions_{};
};

}  // namespace tt::tt_metal::flight_recorder
