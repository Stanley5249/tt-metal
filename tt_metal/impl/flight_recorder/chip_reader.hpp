// SPDX-FileCopyrightText: © 2026 Tenstorrent AI ULC
//
// SPDX-License-Identifier: Apache-2.0

#pragma once

#include <condition_variable>
#include <cstdint>
#include <memory>
#include <mutex>
#include <thread>
#include <unordered_map>
#include <utility>
#include <vector>

#include <tt-metalium/core_coord.hpp>
#include <tt-umd/types/cluster_descriptor_types.hpp>

#include "hostdev/flight_recorder.h"
#include "impl/flight_recorder/load.hpp"
#include "impl/flight_recorder/recorder.hpp"
#include "impl/flight_recorder/sampler.hpp"

namespace tt {
class Cluster;
}

namespace tt::tt_metal::flight_recorder {

// Whether a chip that reads one time slot in 2^level reads this one. Each choice is random, and a slot chosen at one
// level is also chosen at every lower one, so chips that read at different rates still share slots.
bool is_chosen(uint64_t slot, uint32_t level);

// Copies one chip's op records to the host while the workload runs.
//
// Each core's ring in DRAM holds its latest records. Time is cut into slots, and the thread reads everything that all
// cores recorded in some of them. The slots are the same on every chip and do not depend on what the chip runs, so
// every moment of the workload has the same chance to be read, whether it belongs to a short step, a long one or none.
// On request it also reads slow replays, which a ReadRow tells apart from the random slots. The thread never interprets
// a record. Records that a core overwrote first are counted, never guessed.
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
        Cursor cursor;
        uint64_t composed = 0;  // 64-bit extensions of the device's counters
        uint64_t pushed = 0;
        uint32_t replay = 0;
        uint32_t busy = 0;
        uint64_t last_end = 0;
    };

    void enable_cores(Device& device, uint64_t region, uint64_t region_bytes);
    void run();
    uint64_t sample_clock();  // returns the chip's cycles
    void poll();
    std::vector<::flight_recorder::Progress> read_table(uint32_t row, uint32_t rows);
    // A replay that took long, and the records that each core wrote for it.
    struct SlowReplay {
        ReplayRow replay;
        std::vector<std::pair<uint64_t, uint64_t>> records;
    };
    // Writes a row for every replay that has ended.
    void finish_replays(bool closing);
    // Whether the replay took much longer than the latest ones with as many records.
    bool is_slow(const ReplayRow& replay);
    // Reads what was recorded since the last call, or in the slow replays. Both write a ReadRow.
    void read_segment(ReadReason reason, uint64_t limit, double part, uint64_t now_cycles);
    void read_slow_replays(bool closing);
    void finish_read(const ReadRow& read);
    // Reads the records [begin, end) of a core, without those that started before the cycle `since`.
    uint64_t read_records(const Core& core, uint64_t begin, uint64_t end, uint64_t since, ReadRow& read);
    void read_samples(const std::vector<Samplers::Range>& ranges, ReadRow& read);
    void read_condition();  // clock, power and temperature
    void copy_from_dram(void* target, uint32_t bytes, uint32_t bank, uint64_t address);
    uint64_t recorded_bytes() const;
    void update_level(uint64_t elapsed_ns);
    // Bytes per ns that record copies get through the link to this chip.
    double link_rate() const;
    double growth() const;  // bytes that the host hands on for each byte that it copies
    void report_stall();

    Recorder& recorder_;
    const Cluster& cluster_;
    const ChipId chip_;
    const uint8_t opening_;
    const size_t record_bytes_;
    uint64_t control_address_ = 0;
    uint64_t subordinates_address_ = 0;
    uint64_t table_address_ = 0;
    uint32_t ring_records_ = 0;
    std::vector<Core> cores_;
    std::unique_ptr<Samplers> samplers_;  // null when nothing is sampled
    std::unique_ptr<Loaders> loaders_;    // null without extra load

    uint32_t stretches_ = 0;
    uint32_t stretch_ = 0;        // of the current segment
    uint64_t segment_begin_ = 0;  // in cycles
    // Ops that started earlier are left out of the stretch. A core with little work sends records late and its ring
    // reaches far back, so without this the stretch would begin with a few old ops and a long gap.
    uint64_t stretch_begin_ = 0;
    uint32_t level_ = 0;                                         // one slot in 2^level_ is read
    uint32_t next_replay_ = 1;                                   // replays before this one are finished
    uint64_t seen_bytes_ = 0;                                    // recorded_bytes() at the last poll
    double demand_ = 0;                                          // bytes that the cores record per ns
    std::unordered_map<uint64_t, std::vector<uint64_t>> usual_;  // by trace, the lengths of the latest replays
    std::deque<SlowReplay> slow_;                                // not read yet
    double slow_credit_ = 0;                                     // bytes that slow replays may take
    uint64_t copied_bytes_ = 0;
    uint64_t copy_ns_ = 0;
    uint64_t clock_read_ns_ = 0;
    std::vector<std::byte> copy_;
    std::vector<std::byte> rows_;
    TelemetryRow telemetry_{};

    std::mutex mutex_;
    std::condition_variable wake_;
    bool stop_ = false;
    std::thread thread_;
};

}  // namespace tt::tt_metal::flight_recorder
