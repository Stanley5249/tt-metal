// SPDX-FileCopyrightText: © 2026 Tenstorrent AI ULC
//
// SPDX-License-Identifier: Apache-2.0

#pragma once

// Device half of the flight recorder; see hostdev/flight_recorder.h for the record.
//
// BRISC firmware composes a record after it has told the dispatcher that the core is done, and sends records to DRAM in
// batches while the core waits for work. DRAM writes are posted, and the next kernel starts only after they have left
// the core. Level 1 adds one store to the BRISC kernel, because a core loads its next op before the dispatcher lets it
// run, and only the kernel sees that moment. At level 2 the data movement kernels also time themselves and their
// blocking waits, and the marks that kernel authors place are built in.
//
// Included at the end of kernel_profiler.hpp, where it replaces the no-op hooks.

#include <string_view>

#include "api/debug/waypoint.h"
#include "hostdev/flight_recorder.h"
#include "hostdev/split_counter.h"

#if defined(COMPILE_FOR_BRISC) || defined(COMPILE_FOR_NCRISC) || defined(COMPILE_FOR_TRISC)

namespace flight_recorder {

#if defined(COMPILE_FOR_BRISC)
constexpr uint32_t RISC = 0;
#elif defined(COMPILE_FOR_NCRISC)
constexpr uint32_t RISC = 1;
#else
constexpr uint32_t RISC = 2 + COMPILE_FOR_TRISC;
#endif

inline __attribute__((always_inline)) uint32_t clock_low() {
    return *reinterpret_cast<volatile tt_reg_ptr uint32_t*>(RISCV_DEBUG_REG_WALL_CLOCK_L);
}

inline __attribute__((always_inline)) volatile tt_l1_ptr Control* control() {
    return reinterpret_cast<volatile tt_l1_ptr Control*>(GET_MAILBOX_ADDRESS_DEV(profiler.control_vector));
}

constexpr uint32_t RECORD_BYTES = FLIGHT_RECORDER >= 2 ? sizeof(OpRecord) + sizeof(OpWaits) : sizeof(OpRecord);

inline __attribute__((always_inline)) volatile tt_l1_ptr Staging<RECORD_BYTES>* staging() {
    static_assert(offsetof(profiler_msg_t, buffer) == STAGING_OFFSET);
    static_assert(sizeof(Staging<RECORD_BYTES>) <= sizeof(profiler_msg_t::buffer));
    return reinterpret_cast<volatile tt_l1_ptr Staging<RECORD_BYTES>*>(GET_MAILBOX_ADDRESS_DEV(profiler.buffer));
}

#if defined(KERNEL_BUILD)

#if FLIGHT_RECORDER >= 2

struct Span {
    volatile tt_l1_ptr uint32_t& sum;
    const uint32_t start = clock_low();
    inline __attribute__((always_inline)) ~Span() { sum += clock_low() - start; }
};

#define FLIGHT_JOIN_(a, b) a##b
#define FLIGHT_JOIN(a, b) FLIGHT_JOIN_(a, b)
#undef FLIGHT_SPAN
#define FLIGHT_SPAN(mark) \
    const flight_recorder::Span FLIGHT_JOIN(flight_span_, __LINE__) { flight_recorder::staging()->marks[mark] }
#undef FLIGHT_POINT
#define FLIGHT_POINT(mark) \
    flight_recorder::staging()->marks[mark] = flight_recorder::clock_low() - flight_recorder::control()->go

#endif
#if FLIGHT_RECORDER >= 2 && !defined(DISPATCH_KERNEL) && !defined(COMPILE_FOR_TRISC)

// All of this must stay small. A program whose binaries outgrow half of the kernel ring in L1 can no longer be loaded
// while the one before it runs, which costs far more than the instructions do.

// Circular buffers are waited for in the innermost loops, so their sum lives in a register that the compiler never
// uses.
register uint32_t buffer_wait asm("tp");

inline uint32_t semaphore_wait;

struct KernelScope {
    volatile tt_l1_ptr KernelTimes& times = staging()->kernels[RISC];
    inline __attribute__((always_inline)) KernelScope() {
        buffer_wait = 0;
        semaphore_wait = 0;
        const uint32_t now = clock_low();
        times.start = now;
#if defined(COMPILE_FOR_BRISC)
        control()->go = now;
#endif
    }
    inline __attribute__((always_inline)) ~KernelScope() {
        times.end = clock_low();
        times.buffer_wait = buffer_wait;
        times.semaphore_wait = semaphore_wait;
    }
};

// Waypoints already enclose every blocking wait of the dataflow API: the name ends in W before the wait and in D after
// it. The letters before that say what it waits for.
constexpr bool is_wait(std::string_view name, std::string_view a, std::string_view b) {
    const std::string_view wait = name.substr(0, name.size() - 1);
    return (wait == a || wait == b) && (name.back() == 'W' || name.back() == 'D');
}

template <bool is_buffer, bool is_semaphore, bool begins>
inline __attribute__((always_inline)) void waypoint() {
    if constexpr (is_buffer) {
        buffer_wait += begins ? -clock_low() : clock_low();
    } else if constexpr (is_semaphore) {
        semaphore_wait += begins ? -clock_low() : clock_low();
    }
}

#undef DeviceZoneScopedMainChildN
#define DeviceZoneScopedMainChildN(name) flight_recorder::KernelScope flight_recorder_kernel_scope;

#if !defined(WATCHER_ENABLED)
#undef WAYPOINT
#define WAYPOINT(name)                                \
    flight_recorder::waypoint<                        \
        flight_recorder::is_wait(name, "CRB", "CWF"), \
        flight_recorder::is_wait(name, "NS", "NSM"),  \
        std::string_view(name).back() == 'W'>()
#endif

#elif defined(COMPILE_FOR_BRISC) && !defined(DISPATCH_KERNEL)
#undef DeviceZoneScopedMainChildN
#define DeviceZoneScopedMainChildN(name) flight_recorder::control()->go = flight_recorder::clock_low();
#endif
#elif defined(COMPILE_FOR_BRISC)

// The Tensix performance counters; tt-llk's perf_counters headers name the selects. Two banks run all the time, and an
// op's count is the difference between two reads. The FPU bank shows its counts only after a stop, and a start clears
// them. Both act on the rising edge of their bit, so the two values alternate.
constexpr uint32_t COUNTERS_START = 1;
constexpr uint32_t COUNTERS_STOP = 2;
constexpr uint32_t SELECT_FPU = 0 << 8;
constexpr uint32_t SELECT_SFPU = 1 << 8;
constexpr uint32_t SELECT_UNPACK0_BUSY = 7 << 8;
constexpr uint32_t SELECT_PACKER_BUSY = 18 << 8;

// Passes of the idle loop after which a core sends a full batch, or whatever it has.
constexpr uint32_t BATCH_PASSES = 4;
constexpr uint32_t IDLE_PASSES = 4096;

// Firmware statics, so a launch message that the dispatcher overwrites after `done` is never read late.
static uint32_t launch_program;
static uint32_t launch_enables;
static uint32_t words_seen[2];
static uint32_t unpacker_seen;
static uint32_t packer_seen;
static uint32_t composed;
static uint32_t pushed;
static uint32_t replays;
static uint32_t idle_passes;
static uint32_t busy;
static uint32_t last_end_lo;
static uint32_t last_end_hi;

inline __attribute__((always_inline)) void reg_write(uint32_t address, uint32_t value) {
    *reinterpret_cast<volatile tt_reg_ptr uint32_t*>(address) = value;
}

inline __attribute__((always_inline)) uint32_t reg_read32(uint32_t address) {
    return *reinterpret_cast<volatile tt_reg_ptr uint32_t*>(address);
}

// All 64 bits of the wall clock. Reading the low half also latches the high one for the next read, but that would be
// torn if the compiler put a load in between, or if another RISC or the host read this tile's clock just then.
inline __attribute__((always_inline)) void read_clock(uint32_t& high, uint32_t& low) {
    constexpr uint32_t LIVE_HIGH = RISCV_DEBUG_REG_WALL_CLOCK_L + 4;
    kernel_profiler::read_split_counter([] { return reg_read32(LIVE_HIGH); }, clock_low, high, low);
}

// The shift that fits `value` in 16 bits.
inline uint32_t shift_for(uint32_t value) {
    uint32_t shift = 0;
    while (value >> 16) {
        value >>= 1;
        shift++;
    }
    return shift;
}

// Words this core ever received and sent as a NoC master.
inline __attribute__((always_inline)) uint32_t words_received() {
    const uint32_t noc0 = NOC_STATUS_READ_REG(0, NIU_MST_RD_DATA_WORD_RECEIVED);
    const uint32_t noc1 = NOC_STATUS_READ_REG(1, NIU_MST_RD_DATA_WORD_RECEIVED);
    return noc0 + noc1;
}
inline __attribute__((always_inline)) uint32_t words_sent() {
    const uint32_t nonposted0 = NOC_STATUS_READ_REG(0, NIU_MST_NONPOSTED_WR_DATA_WORD_SENT);
    const uint32_t posted0 = NOC_STATUS_READ_REG(0, NIU_MST_POSTED_WR_DATA_WORD_SENT);
    const uint32_t nonposted1 = NOC_STATUS_READ_REG(1, NIU_MST_NONPOSTED_WR_DATA_WORD_SENT);
    const uint32_t posted1 = NOC_STATUS_READ_REG(1, NIU_MST_POSTED_WR_DATA_WORD_SENT);
    return nonposted0 + posted0 + nonposted1 + posted1;
}

inline __attribute__((always_inline)) bool enabled() { return control()->enabled == ENABLED; }

inline void write_to_dram(uint32_t source, uint32_t bank, uint32_t address, uint32_t bytes) {
    ncrisc_noc_fast_write_any_len<DM_DEDICATED_NOC>(
        noc_index,
        write_cmd_buf,
        source,
        get_noc_addr_from_bank_id<true>(bank, address, noc_index),
        bytes,
        NOC_UNICAST_WRITE_VC,
        false,
        false,
        1,
        true,
        true);
}

// Sends the staged records, and then this core's progress to `row` of the table. Runs only between programs, so every
// kernel has drained its own writes.
__attribute__((noinline)) void push(uint32_t row) {
    volatile tt_l1_ptr Control* c = control();
    const uint32_t ring_mask = c->ring_mask;
    uint32_t high;
    uint32_t low;
    read_clock(high, low);
    noc_posted_writes_num_issued[noc_index] = NOC_STATUS_READ_REG(noc_index, NIU_MST_POSTED_WR_REQ_SENT);
    while (pushed != composed) {
        const uint32_t staged = pushed & (STAGING_RECORDS - 1);
        const uint32_t slot = pushed & ring_mask;
        uint32_t count = composed - pushed;
        count = count > STAGING_RECORDS - staged ? STAGING_RECORDS - staged : count;
        count = count > ring_mask + 1 - slot ? ring_mask + 1 - slot : count;
        write_to_dram(
            reinterpret_cast<uint32_t>(staging()->records[staged]),
            c->ring_bank,
            c->ring_address + slot * RECORD_BYTES,
            count * RECORD_BYTES);
        pushed += count;
    }
    const uint32_t words[7] = {replays, composed, pushed, busy, low, last_end_lo, high | last_end_hi << 16};
    volatile tt_l1_ptr uint32_t* out = reinterpret_cast<volatile tt_l1_ptr uint32_t*>(&staging()->progress);
    uint32_t check = 0;
    for (const uint32_t word : words) {
        *out++ = word;
        check ^= word;
    }
    *out = check;
    write_to_dram(
        reinterpret_cast<uint32_t>(&staging()->progress),
        0,
        c->table_address + row * c->table_stride,
        sizeof(Progress));
    while (!ncrisc_noc_posted_writes_sent(noc_index));
    words_seen[1] = words_sent();  // keep the recorder's own traffic out of the next op
    idle_passes = 0;
    busy += clock_low() - low;
}

__attribute__((noinline)) void init() {
    control()->enabled = 0;
    // compose() skips the words of a record that are always zero.
    volatile tt_l1_ptr uint32_t* records = reinterpret_cast<volatile tt_l1_ptr uint32_t*>(staging()->records);
    for (uint32_t i = 0; i < sizeof(Staging<RECORD_BYTES>::records) / sizeof(uint32_t); i++) {
        records[i] = 0;
    }
#if FLIGHT_RECORDER >= 2
    for (uint32_t i = 0; i < MARKS; i++) {
        staging()->marks[i] = 0;
    }
#endif
    // Debug registers keep their values between processes, and a bit that is still set here would hide every edge.
    reg_write(RISCV_DEBUG_REG_PERF_CNT_ALL, 0);
    constexpr uint32_t banks[][2] = {
        {RISCV_DEBUG_REG_PERF_CNT_FPU0, SELECT_FPU},
        {RISCV_DEBUG_REG_PERF_CNT_TDMA_UNPACK0, SELECT_UNPACK0_BUSY},
        {RISCV_DEBUG_REG_PERF_CNT_TDMA_PACK0, SELECT_PACKER_BUSY}};
    for (const auto& [bank, select] : banks) {
        reg_write(bank, 0xFFFFFFFF);  // reference period
        reg_write(bank + 4, select);
        reg_write(bank + 8, 0);
        reg_write(bank + 8, COUNTERS_START);
    }
    // The NoC counters keep counting between processes, so the first op would own all earlier traffic.
    words_seen[0] = words_received();
    words_seen[1] = words_sent();
}

__attribute__((noinline)) void trace_replayed() {
    replays++;
    if (enabled()) {
        push(replays & (REPLAY_MARKS - 1));
    }
}

inline __attribute__((always_inline)) void begin(volatile tt_l1_ptr launch_msg_t* launch) {
    launch_program = launch->kernel_config.host_assigned_id;
    launch_enables = launch->kernel_config.enables & 0x1F;
    control()->go = 0;
}

// The instruction cache is cold here, so this favors little code over few instructions. Register and L1 reads are slow
// but overlap, so they come in groups before their values are needed.
__attribute__((noinline)) void compose() {
    uint32_t now_hi;
    uint32_t now;
    read_clock(now_hi, now);
    const uint32_t is_enabled = control()->enabled;
    const uint32_t enables = launch_enables;
    if (enables == 0 || is_enabled != ENABLED) {
        return;
    }
    uint32_t fpu = 0;
    uint32_t sfpu = 0;
    uint32_t unpacker = 0;
    uint32_t packer = 0;
    if (enables & 8) {
        reg_write(RISCV_DEBUG_REG_PERF_CNT_FPU2, COUNTERS_STOP);
        fpu = reg_read32(RISCV_DEBUG_REG_PERF_CNT_OUT_H_FPU);
        reg_write(RISCV_DEBUG_REG_PERF_CNT_FPU1, SELECT_SFPU);
        const uint32_t unpacker_now = reg_read32(RISCV_DEBUG_REG_PERF_CNT_OUT_H_TDMA_UNPACK);
        const uint32_t packer_now = reg_read32(RISCV_DEBUG_REG_PERF_CNT_OUT_H_TDMA_PACK);
        while (reg_read32(RISCV_DEBUG_REG_PERF_CNT_FPU1) != SELECT_SFPU);  // the output follows the selection later
        sfpu = reg_read32(RISCV_DEBUG_REG_PERF_CNT_OUT_H_FPU);
        reg_write(RISCV_DEBUG_REG_PERF_CNT_FPU1, SELECT_FPU);
        // No kernel runs now, so the next op's count can start here instead of on its launch path.
        reg_write(RISCV_DEBUG_REG_PERF_CNT_FPU2, COUNTERS_START);
        unpacker = unpacker_now - unpacker_seen;
        packer = packer_now - packer_seen;
        unpacker_seen = unpacker_now;
        packer_seen = packer_now;
    }
    const uint32_t received = words_received();
    const uint32_t sent = words_sent();
    const uint32_t reads = received - words_seen[0];
    const uint32_t writes = sent - words_seen[1];
    words_seen[0] = received;
    words_seen[1] = sent;

    const uint32_t go = control()->go;
    const uint32_t cycles = now - go;
    const uint32_t shift = shift_for(cycles);
    const uint32_t noc_shift = shift_for(reads | writes);
    volatile tt_l1_ptr uint32_t* out =
        reinterpret_cast<volatile tt_l1_ptr uint32_t*>(staging()->records[composed & (STAGING_RECORDS - 1)]);
    volatile tt_l1_ptr uint32_t* const first = out;
    uint32_t check = 0;
    const auto word = [&](uint32_t value) __attribute__((always_inline)) {
        *++out = value;
        check ^= value;
    };
    word(launch_program);
    word((replays & 0xFFFF) | (now_hi - (go > now)) << 16);
    word(go);
    word(cycles >> shift | (enables | shift << TIME_SHIFT_BIT | noc_shift << NOC_SHIFT_BIT) << 16);
    word(fpu >> shift | (sfpu >> shift) << 16);
    word(unpacker >> shift | (packer >> shift) << 16);
    word(reads >> noc_shift | (writes >> noc_shift) << 16);
#if FLIGHT_RECORDER >= 2
    const volatile tt_l1_ptr KernelTimes& brisc = staging()->kernels[0];
    const volatile tt_l1_ptr KernelTimes& ncrisc = staging()->kernels[1];
    const uint32_t brisc_start = brisc.start;
    const uint32_t brisc_end = brisc.end;
    const uint32_t brisc_buffer = brisc.buffer_wait;
    const uint32_t brisc_semaphore = brisc.semaphore_wait;
    const uint32_t ncrisc_start = ncrisc.start;
    const uint32_t ncrisc_end = ncrisc.end;
    const uint32_t ncrisc_buffer = ncrisc.buffer_wait;
    const uint32_t ncrisc_semaphore = ncrisc.semaphore_wait;
    const uint32_t has_brisc = 0 - (enables & 1);  // a RISC without a kernel leaves an earlier op's times
    const uint32_t has_ncrisc = 0 - (enables >> 1 & 1);
    word(((brisc_end - brisc_start) >> shift | (brisc_buffer >> shift) << 16) & has_brisc);
    word((brisc_semaphore >> shift & has_brisc) | ((ncrisc_end - ncrisc_start) >> shift << 16 & has_ncrisc));
    word((ncrisc_buffer >> shift | (ncrisc_semaphore >> shift) << 16) & has_ncrisc);
    for (uint32_t i = 0; i < MARKS; i += 2) {
        volatile tt_l1_ptr uint32_t* marks = &staging()->marks[i];
        word(marks[0] >> shift | (marks[1] >> shift) << 16);
        marks[0] = 0;
        marks[1] = 0;
    }
#endif
    const uint32_t sequence = composed & 0xFFFF;
    *first = sequence | (((check ^ (check >> 16)) ^ sequence) << 16);

    last_end_lo = now;
    last_end_hi = now_hi & 0xFFFF;
    composed++;
    idle_passes = 0;
    busy += clock_low() - now;
    if (composed - pushed == STAGING_RECORDS) {
        push(REPLAY_MARKS);
    }
}

// Called on every pass of the loop that waits for a go message.
inline __attribute__((always_inline)) void idle() {
    const uint32_t staged = composed - pushed;
    if (staged != 0 && ++idle_passes > (staged >= PUSH_BATCH ? BATCH_PASSES : IDLE_PASSES)) {
        push(REPLAY_MARKS);
    }
}

struct OpScope {
    inline __attribute__((always_inline)) ~OpScope() { compose(); }
};

#undef DeviceProfilerInit
#define DeviceProfilerInit() flight_recorder::init()
#undef DeviceIncrementTraceCount
#define DeviceIncrementTraceCount() flight_recorder::trace_replayed()
#undef DeviceZoneScopedMainN
#define DeviceZoneScopedMainN(name) flight_recorder::OpScope flight_recorder_op_scope;
#undef DeviceZoneSetCounter
#define DeviceZoneSetCounter(counter) flight_recorder::begin(launch_msg_address)
#undef FLIGHT_RECORDER_GO
#define FLIGHT_RECORDER_GO() (flight_recorder::control()->go = flight_recorder::clock_low())
#undef FLIGHT_RECORDER_IDLE
#define FLIGHT_RECORDER_IDLE() flight_recorder::idle()

#endif

}  // namespace flight_recorder

#endif
