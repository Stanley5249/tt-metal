// SPDX-FileCopyrightText: © 2026 Tenstorrent AI ULC
//
// SPDX-License-Identifier: Apache-2.0

#pragma once

#include <array>
#include <condition_variable>
#include <cstdint>
#include <limits>
#include <memory>
#include <mutex>
#include <thread>
#include <vector>

#include <tt-umd/types/xy_pair.hpp>

#include "hostdev/flight_recorder.h"
#include "impl/flight_recorder/chip_clock.hpp"
#include "impl/flight_recorder/process.hpp"

namespace tt {
class Cluster;
}

namespace tt::tt_metal {

class Device;
class MetalEnvImpl;

namespace flight_recorder {

// Reads one chip's op records while the workload runs.
//
// Each core's ring holds its latest records. The thread follows all of them continuously while the byte budget and
// the link allow. When it falls behind it reads only the trace replays that the sampler chose, so what it does read
// is whole steps. Records that a core overwrote first are counted, never guessed.
class ChipDrain {
public:
    // Enables recording on every worker core of `device` and starts the thread. `index` numbers it for the sampler.
    ChipDrain(Recorder& recorder, MetalEnvImpl& env, Device& device, size_t index);
    // Reads what the chip still holds, for a bounded time.
    ~ChipDrain();
    ChipDrain(const ChipDrain&) = delete;
    ChipDrain& operator=(const ChipDrain&) = delete;

private:
    struct Core {
        CoreCoord logical;
        CoreCoord virtual_core;
        uint32_t bank = 0;
        uint64_t address = 0;
        uint64_t next = 0;      // first record index not yet handled
        uint64_t composed = 0;  // 64-bit extensions of the device's counters
        uint64_t pushed = 0;
        uint32_t busy_cycles = 0;
        uint32_t replays = 0;
        uint32_t running = 0;  // program id, when `started` is ahead of `composed`
        bool in_op = false;
        std::array<uint32_t, ::flight_recorder::TRACE_MARKS> marks{};
    };

    struct Range {
        uint64_t begin = 0;
        uint64_t end = 0;
    };

    void enable_cores(Device& device, uint64_t region, uint64_t region_bytes);
    void write_control(const Core& core, const ::flight_recorder::Control& control, size_t from, size_t to);
    void read_l1(const Core& core, void* target, uint32_t size, uint64_t address);

    void run();
    void poll_control();
    void update_period(uint64_t now, double rate);

    // These return the bytes they read.
    uint64_t drain(double allowance);
    uint64_t drain_all();
    uint64_t drain_sampled(uint32_t replays, uint64_t deadline = std::numeric_limits<uint64_t>::max());
    uint64_t drain_newest(double allowance);
    uint64_t drain_rest(uint64_t start);
    uint64_t read(Core& core, Range range, uint32_t boundary);

    uint32_t started_replays() const;
    uint32_t oldest_mark() const;
    static uint64_t mark(const Core& core, uint32_t replay);
    bool replay_ranges(uint32_t replay, std::vector<Range>& ranges) const;
    void copy_from_dram(const Core& core, const Range& range);
    void drop_overwritten(Core& core, uint64_t margin);
    void write_telemetry();

    bool became_quiet(uint64_t now);
    void report_running();

    RingWriter& ring_;
    ReplaySampler& sampler_;
    const Cluster& cluster_;
    ChipId chip_;
    size_t index_;
    uint64_t control_address_ = 0;
    uint32_t ring_records_ = 0;
    std::vector<Core> cores_;
    std::unique_ptr<ChipClock> clock_;

    std::vector<::flight_recorder::OpRecord> records_;
    uint32_t last_replay_ = 0;  // sampled replays up to this one are done
    uint32_t read_whole_until_ = 0;  // replays up to this one are read even when the sampler skips them
    uint32_t replays_at_last_drain_ = 0;
    uint32_t period_ = 1;
    uint64_t demand_since_ = 0;
    uint64_t demand_from_ = 0;
    uint64_t copy_bytes_ = 0;  // what DRAM reads achieved, which measures the link
    uint64_t copy_ns_ = 0;
    uint64_t quiet_at_ = 0;  // `composed` when the chip last finished an op, and since when
    uint64_t quiet_since_ = 0;
    bool quiet_reported_ = false;
    TelemetryMessage telemetry_{};

    std::mutex mutex_;
    std::condition_variable wake_;
    bool stop_ = false;
    std::thread thread_;
};

}  // namespace flight_recorder
}  // namespace tt::tt_metal
