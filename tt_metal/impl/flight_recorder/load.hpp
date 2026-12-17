// SPDX-FileCopyrightText: © 2026 Tenstorrent AI ULC
//
// SPDX-License-Identifier: Apache-2.0

#pragma once

// Adds DRAM reads that nobody needs while a workload runs, from Ethernet cores that nothing else uses. A recording then
// shows what one more megabyte costs each op, before anyone writes the change that would move it there.
//
// TT_METAL_FLIGHT_RECORDER_LOAD is the size in MB of a burst on each chip, such as 12. hostdev/flight_load.h
// describes when bursts start.

#include <cstdint>
#include <memory>
#include <vector>

#include <tt-metalium/core_coord.hpp>
#include <tt-metalium/program.hpp>
#include <tt-umd/types/cluster_descriptor_types.hpp>

namespace tt {
class Cluster;
}

namespace tt::tt_metal {
class Device;
class MetalEnvImpl;

namespace flight_recorder {

class Recorder;

constexpr size_t LOADERS = 6;  // at most. One reads up to 20 GB/s
constexpr size_t SPARED = 2;   // idle cores left for the samplers

// MB of a burst, or 0 when no load is wanted.
double load_mb();

class Loaders {
public:
    // Runs one kernel on each of `cores`. They read the first `bytes` at `address` of every bank.
    Loaders(
        Recorder& recorder,
        MetalEnvImpl& env,
        Device& device,
        uint8_t opening,
        const std::vector<CoreCoord>& cores,
        uint64_t address,
        uint64_t bytes);
    // Stops the kernels, for a bounded time.
    ~Loaders();
    Loaders(const Loaders&) = delete;
    Loaders& operator=(const Loaders&) = delete;

    // Tells the kernels that this process lives.
    void keep_alive();

private:
    struct Loader {
        CoreCoord virtual_core;
        std::unique_ptr<Program> program;
    };
    const Cluster& cluster_;
    const ChipId chip_;
    uint64_t memory_ = 0;  // LoadMemory in each core's L1
    uint32_t alive_ = 1;
    std::vector<Loader> loaders_;
};

}  // namespace flight_recorder
}  // namespace tt::tt_metal
