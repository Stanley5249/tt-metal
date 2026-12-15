// SPDX-FileCopyrightText: © 2026 Tenstorrent AI ULC
//
// SPDX-License-Identifier: Apache-2.0

#pragma once

#include <cstdint>

#include <tt-umd/types/xy_pair.hpp>

#include "impl/flight_recorder/stream.hpp"

namespace tt {
class Cluster;
}

namespace tt::tt_metal::flight_recorder {

// Reads a chip's Tensix wall clock beside the host clock and writes the pairs to a stream.
class ChipClock {
public:
    // Reads the clock of the core `target`, whose recorder control block is at `control_address`.
    ChipClock(
        Stream<ClockRow>& stream,
        const Cluster& cluster,
        const tt_cxy_pair& target,
        uint64_t control_address,
        uint32_t opening,
        bool remote);

    // Reads the clock, and writes the reading when the rate has changed or `last` is set.
    //
    // Chips lower their clock for milliseconds under load, so the clock is read often, but a reading is only written
    // when the rate changed since the last one, together with the reading before the change.
    void sample(bool last = false);

    // How long to wait between samples. It is shorter while the clock runs slow, because the bound on the error
    // within an interval is the time that the clock lost in it.
    uint64_t interval_ns() const { return slow_ ? 1'000'000 : 5'000'000; }
    bool due() const;

    // Core clock minus register clock in cycles, and the bound on its error.
    int64_t offset() const { return offset_; }
    int64_t offset_error() const { return offset_error_; }

private:
    struct Anchor {
        uint64_t before = 0;
        uint64_t after = 0;
        uint64_t cycles = 0;
        bool written = false;

        double ns() const { return static_cast<double>(before) + static_cast<double>(after - before) / 2; }
    };

    uint32_t read_register(uint64_t address) const;
    Anchor read();
    void write(Anchor& anchor);
    void learn_rate(const Anchor& anchor);
    void calibrate(uint64_t control_address);

    Stream<ClockRow>& stream_;
    const Cluster& cluster_;
    tt_cxy_pair target_;
    uint32_t opening_;
    bool remote_;
    int64_t offset_ = 0;
    int64_t offset_error_ = 0;
    Anchor last_;
    Anchor base_;       // the last one written
    Anchor reference_;  // where the current measurement of the usual rate began
    double ns_per_cycle_ = 0;
    bool slow_ = false;
};

}  // namespace tt::tt_metal::flight_recorder
