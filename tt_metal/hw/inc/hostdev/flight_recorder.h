// SPDX-FileCopyrightText: © 2026 Tenstorrent AI ULC
//
// SPDX-License-Identifier: Apache-2.0

#pragma once

// Layout shared by the flight recorder's firmware (internal/profiler/flight_recorder.hpp) and host
// (impl/flight_recorder). Each Tensix core writes one record per program into its own ring in DRAM and its progress
// into a table there, and the host reads both while the workload runs. The device never waits for the host: a slow host
// loses the oldest records, and the sequence numbers show which.
//
// The control block and the staging ring overlay profiler_msg_t, so the recorder excludes the other profilers.

#include <cstdint>

namespace flight_recorder {

constexpr uint32_t ENABLED = 0xF117C0DE;
constexpr uint32_t STAGING_RECORDS = 64;  // L1 ring between the composer and DRAM; a power of two
constexpr uint32_t PUSH_BATCH = 16;       // a waiting core sends its records when this many are in L1
constexpr uint32_t REPLAY_MARKS = 256;    // trace replays that the table remembers; a power of two

// What one core did for one op. Times are cycles of the core's wall clock. Two exponents in `flags` scale them: a time
// is `field << time_shift`, and a word count is `field << noc_shift`. An op shorter than 65536 cycles is exact, and a
// longer one keeps 15 significant bits of its own length.
struct OpRecord {
    uint16_t sequence;  // low bits of the record's index in the ring's lifetime
    uint16_t check;     // makes the XOR of the record's half-words zero
    uint32_t program;   // host_assigned_id of the launch message
    uint16_t replay;    // low bits of the trace replays this core had seen
    uint16_t start_hi;  // when the go message arrived and the kernels were loaded, 48 bits
    uint32_t start_lo;
    uint16_t cycles;  // until all kernels of this core were done and the dispatcher had been told
    uint16_t flags;   // bits 0-4 enabled RISCs, 5-9 time_shift, 10-14 noc_shift
    uint16_t fpu;     // cycles with an instruction in flight, from the Tensix performance counters
    uint16_t sfpu;
    uint16_t unpacker;   // cycles that unpacker 0 was busy
    uint16_t packer;     // cycles that any packer was busy
    uint16_t noc_read;   // 32-byte words this core received, both NoCs
    uint16_t noc_write;  // 32-byte words this core sent, both NoCs
};
constexpr uint32_t TIME_SHIFT_BIT = 5;
constexpr uint32_t NOC_SHIFT_BIT = 10;
static_assert(sizeof(OpRecord) == 32);

// Follows each OpRecord from level 2 on, and the check covers both. Here the two data movement kernels time
// themselves. The rest of a kernel's time went into moving data, and OpRecord's counters say what the compute threads
// did.
constexpr uint32_t MARKS = 10;
struct OpWaits {
    uint16_t brisc[3];  // how long the kernel ran, waited for a circular buffer, and waited for a semaphore
    uint16_t ncrisc[3];
    uint16_t marks[MARKS];  // level 3: what FLIGHT_SPAN and FLIGHT_POINT of any kernel on the core measured
};
static_assert(sizeof(OpWaits) == sizeof(OpRecord));

// What a data movement kernel leaves in L1 for the composer.
struct KernelTimes {
    uint32_t start;
    uint32_t end;
    uint32_t buffer_wait;
    uint32_t semaphore_wait;
};

// A core's progress. The table in DRAM has one row per core for each of the last REPLAY_MARKS trace replays, written
// when the replay arrives, and after them one row per core that each push renews.
struct Progress {
    uint32_t replay;    // trace replays seen, this one included
    uint32_t composed;  // records written to L1
    uint32_t pushed;    // records sent to DRAM
    uint32_t busy;      // cycles that the recorder itself cost this core
    uint32_t now_lo;
    uint32_t end_lo;  // when the last op ended
    uint16_t now_hi;
    uint16_t end_hi;
    uint32_t check;  // makes the XOR of the row's words zero
};
static_assert(sizeof(Progress) == sizeof(OpRecord));

struct Control {
    // Written by the host. `enabled` goes last.
    uint32_t enabled;
    uint32_t ring_mask;  // records in this core's DRAM ring, minus one
    uint32_t ring_bank;
    uint32_t ring_address;   // bank-relative
    uint32_t table_address;  // this core's entry in the first row of the progress table, in bank 0
    uint32_t table_stride;   // bytes of a row
    // Written by the device.
    uint32_t running;  // program of the op that the core loads or runs, or 0
    uint32_t go;       // when the dispatcher let it run, and 0 before
};

// Follows Control, at profiler_msg_t::buffer.
constexpr uint32_t STAGING_OFFSET = 64 * sizeof(uint32_t);
static_assert(sizeof(Control) <= STAGING_OFFSET);
template <uint32_t RecordBytes>
struct Staging {
    KernelTimes kernels[2];  // BRISC, NCRISC
    uint32_t marks[MARKS];
    alignas(32) Progress progress;
    uint8_t records[STAGING_RECORDS][RecordBytes];
};

}  // namespace flight_recorder
