// SPDX-FileCopyrightText: © 2026 Tenstorrent AI ULC
//
// SPDX-License-Identifier: Apache-2.0

#pragma once

// Reads registers of a chip from the host while a workload runs. TT_METAL_FLIGHT_RECORDER_READ names what to read and
// how many milliseconds apart, such as "firmware=1000,dram=100,eth=100":
//
//   firmware   the block where the chip's firmware reports its clock, power, temperature and throttling
//   dram       words that each DRAM tile sent and received, per NoC
//   eth        words that each chip-to-chip link sent and received
//
// The counters never stop, so the difference of two readings is exact for the time between them, however far apart they
// are. They wrap at 32 bits, which the busiest tile needs more than five seconds for.

#include <cstdint>
#include <string>
#include <vector>

#include <tt-umd/types/cluster_descriptor_types.hpp>
#include <tt-umd/types/core_coordinates.hpp>

namespace tt {
class Cluster;
}

namespace tt::tt_metal {
class Device;
}

namespace tt::tt_metal::flight_recorder {

class Recorder;

class Readings {
public:
    // Writes one definition for every block of registers that it will read.
    Readings(Recorder& recorder, const Cluster& cluster, const Device& device, uint8_t opening);

    // Reads each group whose time has come, or all of them. Throws when the chip does not answer.
    void poll(bool all = false);

private:
    struct Block {
        uint32_t source;
        tt::umd::CoreCoord tile;
        uint64_t address;
        uint32_t words;
    };
    struct Group {
        uint64_t period_ns;
        uint64_t due_ns = 0;
        std::vector<Block> blocks;
    };

    Group firmware() const;
    Group dram() const;
    Group eth(const Device& device) const;

    Recorder& recorder_;
    const Cluster& cluster_;
    const ChipId chip_;
    const uint8_t opening_;
    std::vector<Group> groups_;
    std::vector<uint32_t> words_;
};

}  // namespace tt::tt_metal::flight_recorder
