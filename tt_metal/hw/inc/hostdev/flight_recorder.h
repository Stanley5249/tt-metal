// SPDX-FileCopyrightText: © 2026 Tenstorrent AI ULC
//
// SPDX-License-Identifier: Apache-2.0

#pragma once

// Layout shared by the flight recorder's firmware (internal/profiler/flight_recorder.hpp) and host
// (impl/flight_recorder). Each Tensix core writes one OpRecord per program into its own ring in the DRAM
// profiler region, and the host reads the rings while the workload runs. The device never waits for the host:
// a slow host loses the oldest records, and the sequence numbers show which.
//
// The control block and the staging ring overlay profiler_msg_t, so the recorder excludes the other profilers.

#include <cstdint>

namespace flight_recorder {

constexpr uint32_t ENABLED = 0xF117C0DE;
constexpr uint32_t NUM_RISCS = 5;         // BRISC, NCRISC, TRISC0-2
constexpr uint32_t STAGING_RECORDS = 64;  // L1 ring between the composer and DRAM; a power of two
constexpr uint32_t PUSH_BATCH = 32;       // a busy core pushes when this many records wait in L1
constexpr uint32_t TRACE_MARKS = 32;      // recent trace replays that a core remembers

enum Wait : uint32_t {
    BRISC_CB,   // BRISC waits on a circular buffer
    BRISC_SEM,  // BRISC waits on a semaphore
    BRISC_NOC,  // BRISC waits in a NoC barrier
    NCRISC_CB,
    NCRISC_SEM,
    NCRISC_NOC,
    NUM_WAITS,
};

// Times are cycles of this core's wall clock. Two exponents in `flags` scale the 16-bit fields: a time is
// `field << time_shift`, and a word count is `field << noc_shift`. An op shorter than 65536 cycles is exact, and a
// longer one keeps 15 significant bits of its own length.
//
// The Tensix engine's busy times come from its performance counters and cost the kernels nothing. The waits are timed
// by the kernels, from the first poll that failed, and only when FLIGHT_RECORDER is 2.
struct OpRecord {
    uint16_t sequence;      // low bits of the record's index in the ring's lifetime
    uint16_t check;         // makes the XOR of all 32 half-words zero
    uint32_t program_id;    // host_assigned_id of the launch message
    uint16_t trace_replay;  // low bits of the trace replays this core had seen
    uint16_t start_hi;      // the first kernel start, 48 bits
    uint32_t start_lo;
    uint16_t total;  // first kernel start to the last kernel end
    uint16_t flags;  // bits 0-4 enabled RISCs, 5 BRISC's NoC, 6 dynamic NoC mode, 7-11 time_shift, 12-15 noc_shift
    uint16_t risc_start[NUM_RISCS];  // after the first kernel start
    uint16_t risc_duration[NUM_RISCS];
    uint16_t fpu_busy;
    uint16_t sfpu_busy;
    uint8_t unpack_busy;  // unpacker 0, in units of 256 << time_shift cycles
    uint8_t pack_busy;    // any packer, in the same units
    uint16_t wait[NUM_WAITS];
    uint16_t noc_read_words;   // 32-byte words this core received, both NoCs
    uint16_t noc_write_words;  // 32-byte words this core sent, both NoCs
    uint16_t launch;           // BRISC firmware start to first kernel start, saturated
};
constexpr uint32_t TIME_SHIFT_BIT = 7;
constexpr uint32_t NOC_SHIFT_BIT = 12;
static_assert(sizeof(OpRecord) == 64);

struct RiscSlot {
    uint32_t start;
    uint32_t end;
    uint32_t wait[3];  // circular buffer, semaphore, NoC barrier
};

struct Control {
    // Written by the host. `enabled` goes last.
    uint32_t enabled;
    uint32_t ring_mask;  // records in this core's DRAM ring, minus one
    uint32_t dram_bank;
    uint32_t dram_address;  // bank-relative
    uint32_t ping;
    // Written by the device.
    uint32_t pong;  // echoes ping after pong_hi/pong_lo hold this core's wall clock
    uint32_t pong_hi;
    uint32_t pong_lo;
    uint32_t composed;  // records written to L1
    uint32_t pushed;    // records sent to DRAM
    uint32_t trace_replays;
    uint32_t busy_cycles;  // what the recorder itself cost this core
    uint32_t forced_pushes;
    uint32_t running;      // program of the op that started last
    uint32_t started;      // ops started; one more than `composed` while an op runs
    uint32_t last_end_lo;  // when the last op ended
    uint32_t last_end_hi;
};
static_assert(sizeof(Control) <= 64 * sizeof(uint32_t));

// What a core saw when trace replay N arrived, in slot N mod TRACE_MARKS.
struct TraceMark {
    uint32_t composed;
    uint32_t begin_lo;  // now
    uint32_t end_lo;    // when the op before it ended
    uint16_t begin_hi;
    uint16_t end_hi;
};

// Follows Control, at profiler_msg_t::buffer. The marks come first, so the host reads them together with Control.
constexpr uint32_t STAGING_OFFSET = 64 * sizeof(uint32_t);
struct Staging {
    TraceMark marks[TRACE_MARKS];
    OpRecord records[STAGING_RECORDS];
    RiscSlot riscs[NUM_RISCS];
};

}  // namespace flight_recorder
