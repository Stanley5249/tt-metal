// SPDX-FileCopyrightText: © 2026 Tenstorrent AI ULC
//
// SPDX-License-Identifier: Apache-2.0

#pragma once

#include <condition_variable>
#include <cstdint>
#include <memory>
#include <mutex>
#include <thread>
#include <vector>

#include <tt-metalium/vocabulary/core_coord.hpp>
#include <tt-umd/types/cluster_descriptor_types.hpp>

#include "hostdev/flight_recorder.h"
#include "impl/flight_recorder/readings.hpp"
#include "impl/flight_recorder/recorder.hpp"

namespace tt {
class Cluster;
}

namespace tt::tt_metal::flight_recorder {

// Copies one chip's op records to the host while the workload runs.
//
// Each core's ring in DRAM holds its latest records, and the thread reads all that is new every 50 ms. When a chip
// records faster than its link carries, the cores overwrite some records first. The thread then skips ahead, and starts
// a new stretch. It never interprets a record, and counts the lost ones instead of guessing them.
class ChipReader {
public:
    // Enables recording on every worker core of `device` and starts the thread. `opening` says which opening of the
    // devices in this process this is.
    ChipReader(Recorder& recorder, MetalEnvImpl& env, Device& device, uint8_t opening);
    // Reads what the chip still holds, for a bounded time.
    ~ChipReader();
    ChipReader(const ChipReader&) = delete;
    ChipReader& operator=(const ChipReader&) = delete;

private:
    struct Core {
        CoreCoord logical;
        CoreCoord virtual_core;
        uint32_t bank = 0;
        uint64_t address = 0;
        uint64_t next = 0;      // the first record not read yet
        uint64_t composed = 0;  // 64-bit extensions of the device's counters
        uint64_t pushed = 0;
        uint32_t replay = 0;
        uint32_t busy = 0;
        uint64_t last_end = 0;
    };

    void enable_cores(Device& device, uint64_t region, uint64_t region_bytes);
    void run();     // the thread: follows the chip until it stops or cannot be read any more
    void follow();  // throws when a read of the chip fails
    void sample_clock();
    void poll();
    std::vector<::flight_recorder::Progress> read_table(uint32_t row, uint32_t rows);
    // Writes a row for every replay that has ended.
    void finish_replays(bool closing);
    void read_new_records();
    // Reads the records [begin, end) of a core, without those that started before the stretch.
    void read_records(const Core& core, uint64_t begin, uint64_t end);
    void copy_from_dram(void* target, uint32_t bytes, uint32_t bank, uint64_t address);
    // Bytes per ns that record copies get through the link to this chip.
    double link_rate() const;

    Recorder& recorder_;
    const Cluster& cluster_;
    const ChipId chip_;
    const uint8_t opening_;
    const size_t record_bytes_;
    uint64_t control_address_ = 0;
    uint64_t table_address_ = 0;
    uint32_t ring_records_ = 0;
    std::vector<Core> cores_;
    Readings readings_;

    uint32_t stretch_ = 0;  // rises when records were skipped
    // Ops that started earlier are left out of the stretch. A core with little work sends records late and its ring
    // reaches far back, so without this the stretch would begin with a few old ops and a long gap.
    uint64_t stretch_begin_ = 0;
    uint32_t next_replay_ = 1;  // replays before this one are finished
    double demand_ = 0;         // bytes that the cores record per ns
    uint64_t copied_bytes_ = 0;
    uint64_t copy_ns_ = 0;
    uint64_t clock_read_ns_ = 0;
    uint64_t clock_ = 0;  // the last sample, which gives the cores' 48-bit times their high bits
    std::vector<std::byte> copy_;
    std::vector<std::byte> rows_;
    TelemetryRow telemetry_{};

    std::mutex mutex_;
    std::condition_variable wake_;
    bool stop_ = false;
    std::thread thread_;
};

}  // namespace tt::tt_metal::flight_recorder
