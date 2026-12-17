// SPDX-FileCopyrightText: © 2026 Tenstorrent AI ULC
//
// SPDX-License-Identifier: Apache-2.0

// Reads DRAM in bursts at random times. hostdev/flight_load.h describes the schedule and the shared memory.

#include <cstdint>

#include "api/dataflow/dataflow_api.h"
#include "hostdev/flight_load.h"
#include "hostdev/flight_sampler.h"

using namespace flight_recorder;

namespace {

uint64_t clock_now() {
    const uint32_t low = *reinterpret_cast<volatile uint32_t*>(RISCV_DEBUG_REG_WALL_CLOCK_L);
    return uint64_t{*reinterpret_cast<volatile uint32_t*>(RISCV_DEBUG_REG_WALL_CLOCK_H)} << 32 | low;
}

}  // namespace

void kernel_main() {
    auto* const memory = reinterpret_cast<volatile tt_l1_ptr LoadMemory*>(get_named_compile_time_arg_val("memory"));
    const auto address = [](const volatile tt_l1_ptr LoadTarget& t) { return uint64_t{t.high} << 32 | t.low; };

    const uint32_t shift = memory->slot_shift;
    const uint32_t reads = memory->reads;
    const uint32_t bytes = memory->read_bytes;
    const uint32_t most = memory->most;
    const uint32_t span = memory->span;
    const uint32_t landing = reinterpret_cast<uint32_t>(&memory->landing);
    const uint64_t replays = address(memory->replays);
    const uint32_t seen = reinterpret_cast<uint32_t>(&memory->seen) + memory->replays.low % 32;
    uint64_t banks[LOAD_BANKS];
    for (uint32_t i = 0; i < LOAD_BANKS; i++) {
        banks[i] = address(memory->banks[i]);
    }
    uint32_t bank = memory->first;
    uint32_t offset = 0;
    uint32_t alive = memory->alive;
    uint64_t alive_at = clock_now();
    uint32_t replay = 0;
    uint64_t begin = 0;
    uint32_t slot = 0;
    uint32_t left = 0;  // reads of the current burst
    uint32_t depth = 0;

    while (true) {
        invalidate_l1_cache();
        const uint64_t now = clock_now();
        if (memory->alive != alive) {
            alive = memory->alive;
            alive_at = now;
        }
        if (memory->stop != 0 || now - alive_at > SAMPLER_PATIENCE) {
            break;
        }
        const uint32_t on_way =
            noc_reads_num_issued[noc_index] - NOC_STATUS_READ_REG(noc_index, NIU_MST_RD_RESP_RECEIVED);
        if (left == 0 && on_way == 0) {
            noc_async_read(replays, seen, sizeof(uint32_t));
            noc_async_read_barrier();
            invalidate_l1_cache();
            if (const uint32_t count = *reinterpret_cast<volatile tt_l1_ptr uint32_t*>(seen); count != replay) {
                replay = count;
                begin = now - load_shift(replay, shift);
                slot = ~0u;
            }
        }
        if (replay == 0) {
            continue;
        }
        // What a burst has not read by the end of its slot is dropped.
        if (const uint32_t at = static_cast<uint32_t>((now - begin) >> shift); at != slot) {
            slot = at;
            const uint32_t kind = load_kind(replay, slot);
            left = kind == 0 ? 0 : reads;
            depth = kind == LOAD_BULK ? most : 1;
        }
        if (left == 0 || on_way >= depth) {
            continue;
        }
        left--;
        noc_async_read(banks[bank] + offset, landing, bytes);
        if (++bank == LOAD_BANKS) {
            bank = 0;
            offset = offset + bytes >= span ? 0 : offset + bytes;
        }
    }
    noc_async_read_barrier();
    memory->done = 1;
}
