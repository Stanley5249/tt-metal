// SPDX-FileCopyrightText: © 2026 Tenstorrent USA, Inc.
//
// SPDX-License-Identifier: Apache-2.0

#pragma once

#include <algorithm>
#include <cstdint>
#include <vector>

#include "hostdev/profiler_common.h"

namespace tt::tt_metal {

// One read of a chip's wall clock and the host time around it.
struct ClockAnchor {
    int64_t host_time;  // TracyGetCpuTime() units
    uint64_t cycles;
};

// Markers keep only the low bits of the clock's high half, 44 bits in all, and the clock passes 2^44 cycles every
// five hours or so. `clock_high` is the high half of the same core's clock, read after the marker was, so the marker is
// the latest time at or before it that has these bits. A marker that would precede the clock's start stays as it is,
// which also covers a `clock_high` of 0 for a core whose clock the host does not read.
inline uint64_t marker_cycles(uint32_t high, uint32_t low, uint32_t clock_high) {
    const uint32_t age = (clock_high - high) & kernel_profiler::PROFILER_MARKER_TS_HIGH_MASK;
    return static_cast<uint64_t>(age <= clock_high ? clock_high - age : high) << 32 | low;
}

// The host time of a marker: interpolated between the anchors around it, and at the rate of the sync at mesh open
// outside them. `anchors` is not empty and its cycles increase.
inline double cycles_to_host_time(
    const std::vector<ClockAnchor>& anchors, uint64_t cycles, double host_time_per_cycle) {
    const auto extrapolate = [&](const ClockAnchor& anchor) {
        return anchor.host_time + (static_cast<double>(cycles) - anchor.cycles) * host_time_per_cycle;
    };
    if (cycles <= anchors.front().cycles) {
        return extrapolate(anchors.front());
    }
    if (cycles >= anchors.back().cycles) {
        return extrapolate(anchors.back());
    }
    const auto after =
        std::upper_bound(anchors.begin(), anchors.end(), cycles, [](uint64_t value, const ClockAnchor& anchor) {
            return value < anchor.cycles;
        });
    const ClockAnchor& before = *(after - 1);
    const double fraction =
        static_cast<double>(cycles - before.cycles) / static_cast<double>(after->cycles - before.cycles);
    return static_cast<double>(before.host_time) + fraction * static_cast<double>(after->host_time - before.host_time);
}

}  // namespace tt::tt_metal
