// SPDX-FileCopyrightText: © 2026 Tenstorrent AI ULC
//
// SPDX-License-Identifier: Apache-2.0

#pragma once

#include <array>
#include <condition_variable>
#include <cstdint>
#include <memory>
#include <mutex>
#include <thread>
#include <unordered_map>
#include <vector>

#include <tt-metalium/core_coord.hpp>
#include <tt-umd/types/cluster_descriptor_types.hpp>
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

// Copies one chip's op records to the host while the workload runs.
//
// Each core's ring in DRAM holds its latest records. The thread reads whole trace replays: the ones that the sampler
// chose, and those that took unusually long. It skips the others, and writes one row for every replay either way. It
// never interprets a record. Records that a core overwrote first are counted, never guessed.
class ChipDrain {
public:
    // Enables recording on every worker core of `device` and starts the thread. `index` numbers it for the sampler, and
    // `opening` says which opening of the devices in this process this is.
    ChipDrain(Recorder& recorder, MetalEnvImpl& env, Device& device, size_t index, uint8_t opening);
    // Reads what the chip still holds, for a bounded time.
    ~ChipDrain();
    ChipDrain(const ChipDrain&) = delete;
    ChipDrain& operator=(const ChipDrain&) = delete;

private:
    struct Mark {
        uint64_t composed = 0;  // first record after the replay arrived
        uint64_t begin = 0;
        uint64_t end = 0;  // when the op before it ended
    };

    struct Core {
        CoreCoord logical;
        CoreCoord virtual_core;
        uint32_t bank = 0;
        uint64_t address = 0;
        uint64_t next = 0;       // first record index not yet handled
        uint64_t read_from = 0;  // everything from here to `next` was read
        uint64_t composed = 0;   // 64-bit extensions of the device's counters
        uint64_t pushed = 0;
        uint64_t last_end = 0;
        uint32_t busy_cycles = 0;
        uint32_t replays = 0;
        uint32_t running = 0;  // program id, when `started` is ahead of `composed`
        bool in_op = false;
        std::array<Mark, ::flight_recorder::TRACE_MARKS> marks{};
    };

    struct Range {
        uint64_t begin = 0;
        uint64_t end = 0;
    };

    // How long a trace usually takes on this chip.
    struct Usual {
        double cycles = 0;
        uint32_t seen = 0;
    };

    void enable_cores(Device& device, uint64_t region, uint64_t region_bytes);
    void write_control(const Core& core, const ::flight_recorder::Control& control, size_t from, size_t to);
    void read_l1(const Core& core, void* target, uint32_t size, uint64_t address);

    void run();
    void poll_control();
    static uint64_t next_interval(uint64_t elapsed_ns, uint32_t replays, const Settings& settings);
    void update_period(uint64_t now, double rate);

    // Handles every replay that all cores have left, and the last one too when the chip is closing.
    void finish_replays(uint64_t now, bool closing);
    // Returns false when some of the replay's records are not in DRAM yet.
    bool finish_replay(uint32_t replay, bool closing);
    bool overtakes(const std::vector<Range>& ranges, uint64_t cycles) const;
    void learn_usual(uint64_t trace, double cycles);
    // Reads what followed the newest replay, such as ops outside of any trace, once no further replay comes.
    void read_tail(uint64_t now, bool closing);
    // Reads a range as far as the device still has it, and returns whether it was all there.
    bool read(Core& core, Range range);
    void skip(Core& core, uint64_t until);

    uint32_t started_replays() const;
    uint32_t newest_mark() const;
    uint32_t oldest_mark() const;
    void copy_from_dram(const Core& core, const Range& range);
    void write_telemetry();

    bool became_quiet(uint64_t now);
    void report_running();

    Recorder& recorder_;
    const Cluster& cluster_;
    ChipId chip_;
    size_t index_;
    uint8_t opening_;
    uint64_t control_address_ = 0;
    uint32_t ring_records_ = 0;
    std::vector<Core> cores_;
    std::unique_ptr<ChipClock> clock_;

    std::vector<::flight_recorder::OpRecord> records_;
    std::vector<RecordRow> rows_;
    std::unordered_map<uint64_t, Usual> usual_;
    uint64_t poll_ns_ = 0;
    uint64_t polled_at_ = 0;      // when the cores' counters were read
    double allowance_ = 0;        // bytes that may still be read now
    double slow_allowance_ = 0;   // the part of them that unusually slow replays may take
    uint32_t next_replay_ = 1;    // replays before this one are finished
    uint32_t read_until_ = 0;     // replays up to this one have partly been read as a tail
    uint32_t newest_replay_ = 0;  // and since when no newer one came
    uint64_t newest_since_ = 0;
    uint32_t period_ = 1;
    uint64_t demand_since_ = 0;
    uint64_t demand_from_ = 0;
    uint64_t copy_bytes_ = 0;  // what DRAM reads achieved, which measures the link
    uint64_t copy_ns_ = 0;
    uint64_t quiet_at_ = 0;  // `composed` when the chip last finished an op, and since when
    uint64_t quiet_since_ = 0;
    bool quiet_reported_ = false;
    TelemetryRow telemetry_{};

    std::mutex mutex_;
    std::condition_variable wake_;
    bool stop_ = false;
    std::thread thread_;
};

}  // namespace flight_recorder
}  // namespace tt::tt_metal
