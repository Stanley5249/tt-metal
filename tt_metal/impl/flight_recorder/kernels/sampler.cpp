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

// Compresses one row. flight_sampler.h describes the format.
class RowWriter {
public:
    RowWriter(uint8_t* classes, uint32_t words, const uint32_t* before, uint32_t* now) :
        classes_(classes), data_(classes + sample_class_bytes(words)), before_(before), now_(now) {}

    FORCE_INLINE void put(uint32_t word) {
        check ^= word;
        const uint32_t rotated = word << 1 | word >> 31;
        const int32_t difference = static_cast<int32_t>(rotated - *before_++);
        *now_++ = rotated;
        const uint32_t code = static_cast<uint32_t>(difference) << 1 ^ static_cast<uint32_t>(difference >> 31);
        if (code != 0) {
            *data_++ = code;
            uint32_t size = 1;
            if (code > 0xFF) {
                *data_++ = code >> 8;
                size = 2;
                if (code > 0xFFFF) {
                    *data_++ = code >> 16;
                    *data_++ = code >> 24;
                    size = 3;
                }
            }
            class_ |= size << shift_;
        }
        shift_ += 2;
        if (shift_ == 8) {
            *classes_++ = class_;
            class_ = shift_ = 0;
        }
    }
    // Returns the end of the row.
    uint8_t* finish() {
        if (shift_ != 0) {
            *classes_ = class_;
        }
        return data_;
    }
    uint32_t check = 0;

private:
    uint8_t* classes_;
    uint8_t* data_;
    const uint32_t* before_;
    uint32_t* now_;
    uint32_t class_ = 0;
    uint32_t shift_ = 0;
};

constexpr uint32_t ZEROS[SAMPLE_WORDS] = {};

}  // namespace

void kernel_main() {
    auto* const memory = reinterpret_cast<volatile tt_l1_ptr SamplerMemory*>(get_named_compile_time_arg_val("memory"));
    volatile tt_l1_ptr SamplerControl& control = memory->control;

    const uint32_t period = control.period;
    const uint32_t pages = control.pages;
    const uint32_t ring_blocks = control.ring_blocks;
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

    auto* const previous =
        reinterpret_cast<tt_l1_ptr SamplerMemory*>(get_named_compile_time_arg_val("memory"))->previous;
    auto* const staging = reinterpret_cast<tt_l1_ptr SamplerMemory*>(get_named_compile_time_arg_val("memory"))->staging;
    SampleBlock* block = &staging[0];
    uint8_t* out = block->data;
    uint32_t number = 0;
    uint32_t rows = 0;  // in the block
    uint32_t words = 0;
    uint32_t block_begin = 0;
    const auto send_block = [&]() {
        // The block before has left L1 long ago, so this barrier does not wait.
        noc_async_write_barrier();
        control.blocks = number;
        block->number = number;
        block->rows = rows;
        block->bytes = out - block->data;
        block->words = words;
        block->check = number ^ block->first ^ rows ^ block->bytes ^ block->worker_lo ^ block->worker_hi ^ words;
        noc_async_write(
            reinterpret_cast<uint32_t>(block), ring + number % ring_blocks * sizeof(SampleBlock), sizeof(SampleBlock));
        number++;
        block = &staging[number % 2];
        out = block->data;
        rows = words = 0;
    };

    uint32_t index = 0;
    uint32_t page = 0;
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
        const uint32_t worker_low = value(worker_landings[0]);
        const uint32_t worker_high = value(worker_landings[1]);
        if (rows == 0) {
            block->first = index;
            block->worker_lo = worker_low;
            block->worker_hi = worker_high;
            block_begin = begin;
        }
        RowWriter row(out, SAMPLE_HEAD_WORDS + count, rows < pages ? ZEROS : previous[page], previous[page]);
        row.put(begin);
        row.put(begin_high);
        row.put(worker_low);
        row.put(worker_high);
        row.put(worker_cycles);
        row.put(cycles);
        for (uint32_t i = 0; i < count; i++) {
            row.put(value(landing(i, targets[i].low)));
        }
        out = row.finish();
        words ^= row.check;

        rows++;
        index++;
        page = page + 1 == pages ? 0 : page + 1;
        if (out + SAMPLE_ROW_BYTES > block->data + sizeof(block->data) || begin - block_begin > SAMPLE_BLOCK_CYCLES) {
            send_block();
        }
    }

    if (rows != 0) {
        send_block();
    }
    noc_async_write_barrier();
    control.blocks = number;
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
