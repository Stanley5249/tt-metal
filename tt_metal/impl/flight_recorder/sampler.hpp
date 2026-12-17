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
//   load   words that the loaders (load.hpp) read
//
// TT_METAL_FLIGHT_RECORDER_SAMPLE_NS is the time between two ticks of one sampler (default 10000).

#include <cstddef>
#include <cstdint>
#include <deque>
#include <memory>
#include <span>
#include <string>
#include <string_view>
#include <utility>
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
constexpr uint64_t SAMPLE_RING_BYTES = 2 << 20;

// Which numbers of a ring the host has read: those of the current segment [begin, end), and the latest earlier ones.
struct Cursor {
    using Range = std::pair<uint64_t, uint64_t>;
    static constexpr size_t MOST = 256;  // many more than a ring holds
    uint64_t begin = 0;
    uint64_t end = 0;
    std::deque<Range> earlier;

    void open(uint64_t at);
    // Marks [from, to) as read and returns its parts that were not, in order.
    std::vector<Range> claim(uint64_t from, uint64_t to);

private:
    void keep(Range range);
};

// Whether any register is to be sampled, and whether those of one kind are.
bool is_sampling();
bool is_sampled(std::string_view name);

// The live halves of a Tensix wall clock.
constexpr uint64_t CLOCK_LOW_ADDRESS = 0xFFB121F0;
constexpr uint64_t CLOCK_HIGH_ADDRESS = 0xFFB121F4;

::flight_recorder::SampleTarget sample_target(const CoreCoord& tile, uint64_t address, uint32_t noc = 0);

// Ethernet cores that nothing else uses. The samplers take the first ones and the loaders the last ones.
std::vector<CoreCoord> idle_ethernet_cores(Device& device);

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
    Samplers(
        Recorder& recorder,
        MetalEnvImpl& env,
        Device& device,
        uint8_t opening,
        const std::vector<CoreCoord>& cores,
        const std::vector<CoreCoord>& loaders,
        uint64_t region_end);
    // Stops the kernels, for a bounded time.
    ~Samplers();
    Samplers(const Samplers&) = delete;
    Samplers& operator=(const Samplers&) = delete;

    // Tells the kernels that this process lives.
    void keep_alive();
    // Reads how many blocks each sampler has written.
    void poll();
    // Begins a segment after the blocks written so far.
    void open_segment();

    // Blocks of one sampler.
    struct Range {
        size_t sampler;
        uint64_t begin;
        uint64_t end;
    };
    // What the samplers wrote since the last call, at most `part` of their rings, because they overwrite the rest while
    // the host reads. Adds what it leaves out to `lost`.
    std::vector<Range> newest(double part, uint32_t& lost);
    // The blocks between two moments of the workers' clock that were not read yet.
    std::vector<Range> between(uint64_t begin, uint64_t end, uint32_t& lost);

    // Where a block lies in DRAM.
    struct Place {
        uint32_t bank;
        uint64_t address;
        uint64_t blocks;  // that follow without a wrap
    };
    Place place(size_t sampler, uint64_t block) const;
    // Decodes copied blocks from number `first` on into rows of the stream. Returns how many were intact.
    uint32_t take(size_t sampler, uint64_t first, std::span<const std::byte> blocks, uint32_t stretch);
    uint64_t rows_taken() const { return rows_taken_; }

    uint64_t written_bytes() const;

private:
    struct Sampler {
        CoreCoord logical;
        CoreCoord virtual_core;
        std::unique_ptr<Program> program;
        uint32_t bank = 0;
        std::vector<uint32_t> counts;  // values in each page
        uint64_t written = 0;
        Cursor cursor;
    };

    uint64_t start_of(size_t sampler, uint64_t block) const;  // in the workers' cycles, or 0 when it is gone

    std::vector<ProbeGroup> groups(Device& device, const std::vector<CoreCoord>& loaders) const;
    void launch(Device& device, const CoreCoord& core, const ProbeGroup& pages, uint32_t period);
    void define(size_t sampler, const ProbeGroup& pages, uint32_t period) const;

    Recorder& recorder_;
    const Cluster& cluster_;
    const ChipId chip_;
    const uint8_t opening_;
    uint64_t memory_ = 0;        // SamplerMemory in each core's L1
    uint64_t ring_address_ = 0;  // in each bank
    uint32_t ring_blocks_ = 0;
    uint32_t alive_ = 1;
    std::vector<Sampler> samplers_;
    std::vector<SampledRow> rows_;
    uint64_t rows_taken_ = 0;
};

}  // namespace tt::tt_metal::flight_recorder
