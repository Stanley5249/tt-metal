// SPDX-FileCopyrightText: © 2026 Tenstorrent AI ULC
//
// SPDX-License-Identifier: Apache-2.0

// Reads registers of other tiles at a fixed period and streams them to DRAM. hostdev/flight_sampler.h describes the
// memory it shares with the host.

#include <cstdint>

#include "api/dataflow/dataflow_api.h"
#include "hostdev/flight_sampler.h"

using namespace flight_recorder;

namespace {

uint32_t clock_low() { return *reinterpret_cast<volatile uint32_t*>(RISCV_DEBUG_REG_WALL_CLOCK_L); }
// The register holds the high half of the moment when the low half was last read.
uint32_t clock_high() { return *reinterpret_cast<volatile uint32_t*>(RISCV_DEBUG_REG_WALL_CLOCK_H); }

uint64_t noc_address(uint32_t low, uint32_t high) { return uint64_t{high & ~SAMPLE_NOC_BIT} << 32 | low; }

// The request registers keep their values, so each read sets only what differs. noc_async_read sets everything again
// and is not inlined, which made a tick more than twice as long.
void prepare_reads(uint32_t noc) {
    while (!noc_cmd_buf_ready(noc, read_cmd_buf)) {
    }
    NOC_CMD_BUF_WRITE_REG(noc, read_cmd_buf, NOC_AT_LEN_BE, sizeof(uint32_t));
}

FORCE_INLINE void read_register(uint32_t noc, uint32_t low, uint32_t high, uint32_t destination) {
    while (!noc_cmd_buf_ready(noc, read_cmd_buf)) {
    }
    NOC_CMD_BUF_WRITE_REG(noc, read_cmd_buf, NOC_RET_ADDR_LO, destination);
    NOC_CMD_BUF_WRITE_REG(noc, read_cmd_buf, NOC_TARG_ADDR_LO, low);
    NOC_CMD_BUF_WRITE_REG(noc, read_cmd_buf, NOC_TARG_ADDR_COORDINATE, high);
    NOC_CMD_BUF_WRITE_REG(noc, read_cmd_buf, NOC_CMD_CTRL, NOC_CTRL_SEND_REQ);
    noc_reads_num_issued[noc] += 1;
}

}  // namespace

void kernel_main() {
    auto* const memory = reinterpret_cast<volatile tt_l1_ptr SamplerMemory*>(get_named_compile_time_arg_val("memory"));
    volatile tt_l1_ptr SamplerControl& control = memory->control;

    const uint32_t period = control.period;
    const uint32_t pages = control.pages;
    const uint32_t ring_rows = control.ring_rows;
    const uint64_t ring = noc_address(control.ring_low, control.ring_high);
    const uint32_t worker_coordinate = control.worker_clock[0].high;
    const uint32_t worker_addresses[2] = {control.worker_clock[0].low, control.worker_clock[1].low};
    const auto landing = [&](uint32_t slot, uint32_t address) {
        return reinterpret_cast<uint32_t>(&memory->landing[slot]) + address % SAMPLE_SLOT_BYTES;
    };
    const auto value = [](uint32_t address) { return *reinterpret_cast<volatile tt_l1_ptr uint32_t*>(address); };
    const uint32_t worker_landings[2] = {
        landing(SAMPLE_VALUES, worker_addresses[0]), landing(SAMPLE_VALUES + 1, worker_addresses[1])};
    prepare_reads(0);
    prepare_reads(1);

    uint32_t index = 0;
    uint32_t page = 0;
    uint32_t ring_row = 0;
    uint32_t alive = control.alive;
    uint32_t next = clock_low();
    uint32_t alive_at = next;

    while (true) {
        invalidate_l1_cache();
        if (control.alive != alive) {
            alive = control.alive;
            alive_at = clock_low();
        }
        if (control.stop != 0 || clock_low() - alive_at > SAMPLER_PATIENCE) {
            break;
        }

        const volatile tt_l1_ptr SampleSelect& select = control.selects[page];
        if (select.cores != 0) {
            const uint32_t source = landing(SAMPLE_VALUES + 2, select.low);
            *reinterpret_cast<volatile tt_l1_ptr uint32_t*>(source) = select.value;
            noc_async_write_multicast(source, noc_address(select.low, select.high), sizeof(uint32_t), select.cores);
            noc_async_write_barrier();
        }

        if (static_cast<int32_t>(clock_low() - next) > 0) {
            next = clock_low();  // the tick before took longer than the period
        }
        while (static_cast<int32_t>(clock_low() - next) < 0) {
        }
        const uint32_t begin = clock_low();
        const uint32_t begin_high = clock_high();
        next += period;

        read_register(0, worker_addresses[0], worker_coordinate, worker_landings[0]);
        noc_async_read_barrier(0);
        const uint32_t worker_cycles = clock_low() - begin;

        read_register(0, worker_addresses[1], worker_coordinate, worker_landings[1]);

        const uint32_t count = control.counts[page];
        const volatile tt_l1_ptr SampleTarget* const targets = control.targets[page];
        for (uint32_t i = 0; i < count; i++) {
            const uint32_t low = targets[i].low;
            const uint32_t high = targets[i].high;
            read_register(high >> 31, low, high & ~SAMPLE_NOC_BIT, landing(i, low));
        }
        noc_async_read_barrier(0);
        noc_async_read_barrier(1);
        const uint32_t cycles = clock_low() - begin;

        invalidate_l1_cache();
        const uint32_t half = index / SAMPLE_BATCH % 2;
        volatile tt_l1_ptr SampleRow& row = memory->staging[half][index % SAMPLE_BATCH];
        const uint32_t worker_low = value(worker_landings[0]);
        const uint32_t worker_high = value(worker_landings[1]);
        const uint32_t short_cycles = worker_cycles < 0xFFFF ? worker_cycles : 0xFFFF;
        uint32_t check = index ^ page ^ short_cycles << 16 ^ begin ^ begin_high ^ worker_low ^ worker_high ^ cycles;
        row.index = index;
        row.page = page;
        row.worker_cycles = short_cycles;
        row.begin_lo = begin;
        row.begin_hi = begin_high;
        row.worker_lo = worker_low;
        row.worker_hi = worker_high;
        row.cycles = cycles;
        for (uint32_t i = 0; i < SAMPLE_VALUES; i++) {
            const uint32_t word = i < count ? value(landing(i, targets[i].low)) : 0;
            row.values[i] = word;
            check ^= word;
        }
        row.check = check;

        index++;
        page = page + 1 == pages ? 0 : page + 1;
        if (index % SAMPLE_BATCH == 0) {
            // The batch before has left L1 long ago, so this barrier does not wait.
            noc_async_write_barrier();
            control.rows = index - SAMPLE_BATCH;
            noc_async_write(
                reinterpret_cast<uint32_t>(&memory->staging[half]),
                ring + ring_row * sizeof(SampleRow),
                sizeof(memory->staging[half]));
            ring_row += SAMPLE_BATCH;
            if (ring_row == ring_rows) {
                ring_row = 0;
            }
        }
    }

    noc_async_write_barrier();
    control.rows = index - index % SAMPLE_BATCH;
    for (uint32_t i = 0; i < pages; i++) {
        const volatile tt_l1_ptr SampleSelect& select = control.selects[i];
        if (select.cores != 0) {  // leave the debug register off
            const uint32_t source = landing(SAMPLE_VALUES + 2, select.low);
            *reinterpret_cast<volatile tt_l1_ptr uint32_t*>(source) = 0;
            noc_async_write_multicast(source, noc_address(select.low, select.high), sizeof(uint32_t), select.cores);
            noc_async_write_barrier();
        }
    }
    control.done = 1;
}
