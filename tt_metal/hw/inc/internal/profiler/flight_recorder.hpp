// SPDX-FileCopyrightText: © 2026 Tenstorrent AI ULC
//
// SPDX-License-Identifier: Apache-2.0

#pragma once

// Device half of the flight recorder; see hostdev/flight_recorder.h for the record.
//
// Every kernel stamps its start and end in L1, and at level 2 also sums its blocking waits. BRISC
// firmware reads those after it has told the dispatcher that the core is done, composes one record in L1, and
// sends records to DRAM while it waits for the next go. A core that never idles sends a batch when its L1 ring
// is half full. DRAM writes are posted and drained before the next kernel reads the NoC counters.
//
// Included at the end of kernel_profiler.hpp, where it replaces the no-op hooks.

#include "api/debug/waypoint.h"
#include "hostdev/flight_recorder.h"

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

inline __attribute__((always_inline)) volatile tt_l1_ptr Staging* staging() {
    static_assert(offsetof(profiler_msg_t, buffer) == STAGING_OFFSET);
    return reinterpret_cast<volatile tt_l1_ptr Staging*>(GET_MAILBOX_ADDRESS_DEV(profiler.buffer));
}

#if defined(KERNEL_BUILD) && !defined(DISPATCH_KERNEL)

constexpr uint32_t WAIT_CB = 0;
constexpr uint32_t WAIT_SEM = 1;
constexpr uint32_t WAIT_NOC = 2;
inline uint32_t waits[3];

struct KernelScope {
    volatile tt_l1_ptr RiscSlot* slot = &staging()->riscs[RISC];
    inline __attribute__((always_inline)) KernelScope() {
        waits[0] = waits[1] = waits[2] = 0;
        slot->start = clock_low();
    }
    inline __attribute__((always_inline)) ~KernelScope() {
        slot->end = clock_low();
        slot->wait[0] = waits[0];
        slot->wait[1] = waits[1];
        slot->wait[2] = waits[2];
    }
};

// Waypoints already enclose every blocking wait of the dataflow API: the name ends in W before the wait and in D after
// it. The other letters say what it waits for. These stay out of line: a kernel waits in many places, and a program
// whose binaries outgrow half of the kernel ring in L1 can no longer be loaded while the one before it runs.
inline uint32_t wait_start;
__attribute__((noinline)) void wait_begins() { wait_start = clock_low(); }
template <uint32_t kind>
__attribute__((noinline)) void wait_ends() {
    waits[kind] += clock_low() - wait_start;
}

// A name of three or four letters without its last one, as a number.
constexpr uint32_t waypoint_subject(const char* name) {
    uint32_t subject = 0;
    for (; name[1] != 0; name++) {
        subject = subject << 8 | static_cast<uint8_t>(name[0]);
    }
    return subject;
}
constexpr char waypoint_end(const char* name) {
    while (name[1] != 0) {
        name++;
    }
    return name[0];
}
constexpr uint32_t NOT_A_WAIT = 3;
constexpr uint32_t wait_kind(uint32_t subject) {
    for (const char* name : {"CRB_", "CWF_"}) {
        if (subject == waypoint_subject(name)) {
            return WAIT_CB;
        }
    }
    for (const char* name : {"NS_", "NSM_", "NSD_"}) {
        if (subject == waypoint_subject(name)) {
            return WAIT_SEM;
        }
    }
    // Barriers for reads, writes, sent writes, atomics and all of them, also by transaction id.
    for (const char* name : {"NRB_", "NWB_", "NWF_", "NAB_", "NFB_", "NBT_", "NWT_", "NFT_"}) {
        if (subject == waypoint_subject(name)) {
            return WAIT_NOC;
        }
    }
    return NOT_A_WAIT;
}

template <uint32_t subject, char end>
inline __attribute__((always_inline)) void waypoint() {
    constexpr uint32_t kind = wait_kind(subject);
    if constexpr (kind != NOT_A_WAIT && end == 'W') {
        wait_begins();
    } else if constexpr (kind != NOT_A_WAIT && end == 'D') {
        wait_ends<kind>();
    }
}

#undef DeviceZoneScopedMainChildN
#define DeviceZoneScopedMainChildN(name) flight_recorder::KernelScope flight_recorder_kernel_scope;

#if FLIGHT_RECORDER >= 2 && !defined(COMPILE_FOR_TRISC) && !defined(WATCHER_ENABLED)
#undef WAYPOINT
#define WAYPOINT(name) \
    flight_recorder::waypoint<flight_recorder::waypoint_subject(name), flight_recorder::waypoint_end(name)>()
#endif

#elif defined(COMPILE_FOR_BRISC) && !defined(KERNEL_BUILD)

// Performance counter banks: reference period, mode (counter select in bits 8+), and control registers, and the
// count. tt-llk's perf_counters headers name the selects.
struct CounterBank {
    uint32_t control;  // address of the third register
    uint32_t count;
};
constexpr CounterBank FPU_BANK{RISCV_DEBUG_REG_PERF_CNT_FPU2, RISCV_DEBUG_REG_PERF_CNT_OUT_H_FPU};
constexpr CounterBank UNPACK_BANK{RISCV_DEBUG_REG_PERF_CNT_TDMA_UNPACK2, RISCV_DEBUG_REG_PERF_CNT_OUT_H_TDMA_UNPACK};
constexpr CounterBank PACK_BANK{RISCV_DEBUG_REG_PERF_CNT_TDMA_PACK2, RISCV_DEBUG_REG_PERF_CNT_OUT_H_TDMA_PACK};
constexpr uint32_t SELECT_FPU = 0;
constexpr uint32_t SELECT_SFPU = 1;
constexpr uint32_t SELECT_UNPACK0_BUSY = 7;
constexpr uint32_t SELECT_PACKER_BUSY = 18;

// Firmware statics, so a launch message that the dispatcher overwrites after `done` is never read late.
static uint32_t launch_start;
static uint32_t launch_program;
static uint32_t launch_flags;
static uint32_t words_seen[2];
static uint32_t composed;
static uint32_t pushed;

inline __attribute__((always_inline)) void reg_write(uint32_t address, uint32_t value) {
    *reinterpret_cast<volatile tt_reg_ptr uint32_t*>(address) = value;
}

inline __attribute__((always_inline)) uint32_t reg_read32(uint32_t address) {
    return *reinterpret_cast<volatile tt_reg_ptr uint32_t*>(address);
}

__attribute__((noinline)) void read_clock(uint32_t& high, uint32_t& low) {
    volatile tt_reg_ptr uint32_t* clock = reinterpret_cast<volatile tt_reg_ptr uint32_t*>(RISCV_DEBUG_REG_WALL_CLOCK_L);
    kernel_profiler::read_split_counter(
        [clock]() -> uint32_t { return clock[1]; }, [clock]() -> uint32_t { return clock[0]; }, high, low);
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

// Words this core moved as a NoC master since the last call.
inline uint32_t noc_words(uint32_t direction) {
    uint32_t total = 0;
    for (uint32_t noc = 0; noc < NUM_NOCS; noc++) {
        if (direction == 0) {
            total += NOC_STATUS_READ_REG(noc, NIU_MST_RD_DATA_WORD_RECEIVED);
        } else {
            total += NOC_STATUS_READ_REG(noc, NIU_MST_NONPOSTED_WR_DATA_WORD_SENT);
            total += NOC_STATUS_READ_REG(noc, NIU_MST_POSTED_WR_DATA_WORD_SENT);
        }
    }
    const uint32_t moved = total - words_seen[direction];
    words_seen[direction] = total;
    return moved;
}

// Both writes matter: a bank starts and stops on a rising edge.
inline __attribute__((always_inline)) void control_counters(uint32_t value) {
    reg_write(FPU_BANK.control, value);
    reg_write(UNPACK_BANK.control, value);
    reg_write(PACK_BANK.control, value);
}

inline __attribute__((always_inline)) void select_counter(const CounterBank& bank, uint32_t select) {
    reg_write(bank.control - 4, select << 8);
    while (reg_read32(bank.control - 4) != select << 8);  // the output follows the selection later
}

// Sends the staged records to DRAM. Runs only between programs, so every kernel has drained its own writes.
__attribute__((noinline)) void push() {
    volatile tt_l1_ptr Control* c = control();
    const uint32_t ring_mask = c->ring_mask;
    noc_posted_writes_num_issued[noc_index] = NOC_STATUS_READ_REG(noc_index, NIU_MST_POSTED_WR_REQ_SENT);
    while (pushed != composed) {
        const uint32_t staged = pushed & (STAGING_RECORDS - 1);
        const uint32_t slot = pushed & ring_mask;
        uint32_t count = composed - pushed;
        if (count > STAGING_RECORDS - staged) {
            count = STAGING_RECORDS - staged;
        }
        if (count > ring_mask + 1 - slot) {
            count = ring_mask + 1 - slot;
        }
        const uint64_t target =
            get_noc_addr_from_bank_id<true>(c->dram_bank, c->dram_address + slot * sizeof(OpRecord), noc_index);
        ncrisc_noc_fast_write_any_len<DM_DEDICATED_NOC>(
            noc_index,
            write_cmd_buf,
            reinterpret_cast<uint32_t>(&staging()->records[staged]),
            target,
            count * sizeof(OpRecord),
            NOC_UNICAST_WRITE_VC,
            false,
            false,
            1,
            true,
            true);
        pushed += count;
    }
    while (!ncrisc_noc_posted_writes_sent(noc_index));
    noc_words(1);  // keep the recorder's own traffic out of the next op
    c->pushed = pushed;
}

inline __attribute__((always_inline)) bool enabled() { return control()->enabled == ENABLED; }

__attribute__((noinline)) void init() {
    volatile tt_l1_ptr uint32_t* words = reinterpret_cast<volatile tt_l1_ptr uint32_t*>(control());
    for (uint32_t i = 0; i < sizeof(Control) / sizeof(uint32_t); i++) {
        words[i] = 0;
    }
    for (const CounterBank& bank : {FPU_BANK, UNPACK_BANK, PACK_BANK}) {
        reg_write(bank.control - 8, 0xFFFFFFFF);
    }
    select_counter(FPU_BANK, SELECT_FPU);
    select_counter(UNPACK_BANK, SELECT_UNPACK0_BUSY);
    select_counter(PACK_BANK, SELECT_PACKER_BUSY);
}

__attribute__((noinline)) void trace_replayed() {
    volatile tt_l1_ptr Control* c = control();
    const uint32_t replay = c->trace_replays + 1;
    uint32_t high;
    uint32_t low;
    read_clock(high, low);
    volatile tt_l1_ptr TraceMark* mark = &staging()->marks[replay % TRACE_MARKS];
    mark->composed = composed;
    mark->begin_lo = low;
    mark->begin_hi = high;
    mark->end_lo = c->last_end_lo;
    mark->end_hi = c->last_end_hi;
    c->trace_replays = replay;
}

__attribute__((noinline)) void begin(volatile tt_l1_ptr launch_msg_t* launch) {
    launch_start = clock_low();
    launch_program = launch->kernel_config.host_assigned_id;
    launch_flags = (launch->kernel_config.enables & 0x1F) | ((launch->kernel_config.brisc_noc_id & 1) << 5) |
                   ((launch->kernel_config.brisc_noc_mode == DM_DYNAMIC_NOC) << 6);
    control()->running = launch_program;
    control()->started = composed + ((launch_flags & 0x1F) != 0);
    control_counters(0);
    control_counters(1);
}

// Writes a record to L1 and folds its check as it goes.
struct RecordWriter {
    volatile tt_l1_ptr uint32_t* out;
    uint32_t check = 0;

    inline __attribute__((always_inline)) void word(uint32_t value) {
        *out++ = value;
        check ^= value;
    }
    inline __attribute__((always_inline)) void pair(uint32_t first, uint32_t second) { word(first | second << 16); }
};

// The instruction cache is cold here, so this favors little code over few instructions.
__attribute__((noinline)) void compose() {
    const uint32_t flags = launch_flags;
    if ((flags & 0x1F) == 0 || !enabled()) {
        return;
    }
    uint32_t now_hi;
    uint32_t now;
    read_clock(now_hi, now);
    control_counters(0);
    control_counters(2);

    // Ages count back from now, so a wrap of the clock's low word cannot reorder them. The first ten values are the
    // record's starts and durations in order, and the last six are its waits.
    uint32_t values[2 * NUM_RISCS + NUM_WAITS];
    uint32_t oldest = 0;
    uint32_t newest = 0xFFFFFFFF;
    volatile tt_l1_ptr RiscSlot* slot = staging()->riscs;
    for (uint32_t risc = 0; risc < NUM_RISCS; risc++, slot++) {
        uint32_t start = 0;
        uint32_t duration = 0;
        if (flags & (1u << risc)) {
            start = now - slot->start;
            const uint32_t end = now - slot->end;
            duration = start - end;
            oldest = start > oldest ? start : oldest;
            newest = end < newest ? end : newest;
        }
        values[risc] = start;
        values[NUM_RISCS + risc] = duration;
    }
    for (uint32_t risc = 0; risc < NUM_RISCS; risc++) {
        values[risc] = values[risc] != 0 ? oldest - values[risc] : 0;
    }
    uint32_t fpu = 0;
    uint32_t sfpu = 0;
    uint32_t unpack = 0;
    uint32_t pack = 0;
    if (flags & 8) {
        fpu = reg_read32(FPU_BANK.count);
        select_counter(FPU_BANK, SELECT_SFPU);
        sfpu = reg_read32(FPU_BANK.count);
        reg_write(FPU_BANK.control - 4, SELECT_FPU << 8);
        unpack = reg_read32(UNPACK_BANK.count);
        pack = reg_read32(PACK_BANK.count);
    }
#if FLIGHT_RECORDER >= 2
    volatile tt_l1_ptr RiscSlot* riscs = staging()->riscs;
    for (uint32_t kind = 0; kind < 3; kind++) {
        values[2 * NUM_RISCS + BRISC_CB + kind] = flags & 1 ? riscs[0].wait[kind] : 0;
        values[2 * NUM_RISCS + NCRISC_CB + kind] = flags & 2 ? riscs[1].wait[kind] : 0;
    }
#else
    for (uint32_t kind = 0; kind < NUM_WAITS; kind++) {
        values[2 * NUM_RISCS + kind] = 0;
    }
#endif
    const uint32_t reads = noc_words(0);
    const uint32_t writes = noc_words(1);
    const uint32_t time_shift = shift_for(oldest - newest);
    const uint32_t noc_shift = shift_for(reads | writes);
    const uint32_t start_lo = now - oldest;
    const uint32_t launched = now - launch_start;
    uint32_t launch = launched > oldest ? (launched - oldest) >> time_shift : 0;
    launch = launch > 0xFFFF ? 0xFFFF : launch;

    volatile tt_l1_ptr Control* c = control();
    volatile tt_l1_ptr uint32_t* record =
        reinterpret_cast<volatile tt_l1_ptr uint32_t*>(&staging()->records[composed & (STAGING_RECORDS - 1)]);
    RecordWriter w{record + 1};
    w.word(launch_program);
    w.pair(c->trace_replays & 0xFFFF, (now_hi - (start_lo > now)) & 0xFFFF);
    w.word(start_lo);
    w.pair((oldest - newest) >> time_shift, flags | time_shift << TIME_SHIFT_BIT | noc_shift << NOC_SHIFT_BIT);
    const auto pairs = [&](uint32_t first, uint32_t last) __attribute__((always_inline)) {
        for (uint32_t i = first; i < last; i += 2) {
            w.pair(values[i] >> time_shift, values[i + 1] >> time_shift);
        }
    };
    const auto byte = [&](uint32_t cycles) __attribute__((always_inline)) {
        const uint32_t units = ((cycles >> time_shift) + 128) >> 8;
        return units > 0xFF ? 0xFF : units;
    };
    pairs(0, 2 * NUM_RISCS);
    w.pair(fpu >> time_shift, sfpu >> time_shift);
    // The waits follow the two bytes, so each word holds one value of two neighbors.
    w.pair(byte(unpack) | byte(pack) << 8, values[2 * NUM_RISCS] >> time_shift);
    pairs(2 * NUM_RISCS + 1, 2 * NUM_RISCS + NUM_WAITS - 1);
    w.pair(values[2 * NUM_RISCS + NUM_WAITS - 1] >> time_shift, reads >> noc_shift);
    w.pair(writes >> noc_shift, launch);
    const uint32_t sequence = composed & 0xFFFF;
    *record = sequence | (((w.check ^ (w.check >> 16)) ^ sequence) << 16);

    const uint32_t end_lo = now - newest;
    c->last_end_lo = end_lo;
    c->last_end_hi = now_hi - (end_lo > now);
    composed++;
    c->composed = composed;
    if (composed - pushed >= PUSH_BATCH) {
        c->forced_pushes = c->forced_pushes + 1;
        push();
    }
    c->busy_cycles = c->busy_cycles + (clock_low() - now);
}

// Called on every pass of the loop that waits for a go message.
inline __attribute__((always_inline)) void idle() {
    if (composed != pushed) {
        push();
    }
    volatile tt_l1_ptr Control* c = control();
    const uint32_t ping = c->ping;
    if (ping != c->pong && enabled()) {
        uint32_t high;
        uint32_t low;
        read_clock(high, low);
        c->pong_hi = high;
        c->pong_lo = low;
        c->pong = ping;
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
#undef FLIGHT_RECORDER_IDLE
#define FLIGHT_RECORDER_IDLE() flight_recorder::idle()

#endif

}  // namespace flight_recorder

#endif
