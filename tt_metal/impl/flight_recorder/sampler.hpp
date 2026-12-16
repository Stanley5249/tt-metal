// SPDX-FileCopyrightText: © 2026 Tenstorrent AI ULC
//
// SPDX-License-Identifier: Apache-2.0

#pragma once

// Reads hardware registers of a chip at a fixed period while a workload runs, from Ethernet cores that nothing else
// uses. TT_METAL_FLIGHT_RECORDER_SAMPLE names what to read, as a comma-separated list:
//
//   dram   32-byte words that each DRAM tile sent and received, per NoC
//   pcie   the same for the PCIe tile
//   core   the same for each worker core's L1
//   eth    words that each chip-to-chip link sent, received and sent again
//   noc    which virtual channels of each router's outgoing links are held and blocked
//   pc     the program counter of each RISC of each worker core
//
// TT_METAL_FLIGHT_RECORDER_SAMPLE_NS is the time between two ticks of one sampler (default 10000).

#include <cstddef>
#include <cstdint>
#include <memory>
#include <string>
#include <string_view>
#include <vector>

#include <tt-metalium/core_coord.hpp>
#include <tt-metalium/program.hpp>
#include <tt-umd/types/cluster_descriptor_types.hpp>

#include "hostdev/flight_sampler.h"
#include "impl/flight_recorder/recorder.hpp"

namespace tt {
class Cluster;
}

namespace tt::tt_metal::flight_recorder {

// The part of each DRAM bank's profiler region that holds one sampler's ring.
constexpr uint64_t SAMPLE_RING_BYTES = 8 << 20;

// Whether any register is to be sampled, and whether those of one kind are.
bool is_sampling();
bool is_sampled(std::string_view name);

// One register, and what it stands for.
struct Probe {
    std::string metric;
    ::flight_recorder::SampleTarget target;
    uint8_t noc = 0;  // the NoC that the register describes
    CoreCoord tile;   // NoC 0 coordinates
    int bank = -1;    // the DRAM bank that this port serves
    int channel = -1;
    CoreCoord worker{};  // logical
    bool is_worker = false;
};

struct ProbePage {
    std::vector<Probe> probes;
    ::flight_recorder::SampleSelect select{};
};

// Pages that one sampler must read in turn.
using ProbeGroup = std::vector<ProbePage>;

class Samplers {
public:
    // Launches one kernel on each Ethernet core that it needs, and writes a definition for every register. The rings
    // take the last SAMPLE_RING_BYTES of the region in each bank.
    Samplers(Recorder& recorder, MetalEnvImpl& env, Device& device, uint8_t opening, uint64_t region_end);
    // Stops the kernels, for a bounded time.
    ~Samplers();
    Samplers(const Samplers&) = delete;
    Samplers& operator=(const Samplers&) = delete;

    // Tells the kernels that this process lives.
    void keep_alive();
    // Reads how many rows each sampler has written.
    void poll();
    // Forgets the rows written so far, so the next read begins here.
    void skip();
    // Forgets all but the latest part of what the rings can hold, when reading takes so long that the samplers would
    // overwrite the rest.
    void keep_latest(double part);

    // The next rows to copy, at most `bytes`. Empty when there are none.
    struct Piece {
        uint32_t bank;
        uint64_t address;
        uint32_t rows;
        size_t sampler;
    };
    Piece next(uint32_t bytes) const;
    // Writes copied rows to the stream.
    void take(const Piece& piece, const std::byte* rows, TelemetryRow& telemetry);

    uint64_t written_bytes() const;

private:
    struct Sampler {
        CoreCoord logical;
        CoreCoord virtual_core;
        std::unique_ptr<Program> program;
        uint32_t bank = 0;
        uint64_t written = 0;
        uint64_t next = 0;
    };

    std::vector<ProbeGroup> groups(Device& device) const;
    void launch(Device& device, const CoreCoord& core, const ProbeGroup& pages, uint32_t period);
    void define(size_t sampler, const ProbeGroup& pages, uint32_t period) const;

    Recorder& recorder_;
    const Cluster& cluster_;
    const ChipId chip_;
    const uint8_t opening_;
    uint64_t memory_ = 0;        // SamplerMemory in each core's L1
    uint64_t ring_address_ = 0;  // in each bank
    uint32_t ring_rows_ = 0;
    uint32_t alive_ = 1;
    std::vector<Sampler> samplers_;
    std::vector<SampledRow> rows_;
};

}  // namespace tt::tt_metal::flight_recorder
