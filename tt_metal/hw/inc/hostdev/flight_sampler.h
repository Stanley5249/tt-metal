// SPDX-FileCopyrightText: © 2026 Tenstorrent AI ULC
//
// SPDX-License-Identifier: Apache-2.0

#pragma once

// Layout shared by the flight recorder's register sampler (impl/flight_recorder/kernels/sampler.cpp) and its host side
// (impl/flight_recorder/sampler.hpp). A sampler is an idle Ethernet core that reads a list of registers of other tiles
// over the NoC at a fixed period, and writes one row per tick to a ring in DRAM. The cores that run the workload do
// nothing for it. The sampler never waits for the host, so a slow host loses the oldest rows.
//
// Rows travel in blocks of a fixed size, compressed without loss. Most registers change little between two ticks, so
// each word of a row is rotated left by one bit, which moves the flag of a program counter out of the way, and stored
// as its difference from the same word of the page's previous row. The difference, with its sign in the lowest bit,
// takes 0, 1, 2 or 4 bytes, and two bits say which. The first row of each page in a block is stored against zeros, so a
// host can decode every block alone.
//
// A list has pages, and each tick reads the next page. So one sampler can cover more registers at a lower rate.

#include <cstdint>

namespace flight_recorder {

constexpr uint32_t SAMPLE_VALUES = 64;
constexpr uint32_t SAMPLE_PAGES = 16;
constexpr uint32_t SAMPLE_BLOCK_BYTES = 16 << 10;

// The words that start each row. Times are cycles of the sampler's own wall clock. A tick first reads the wall clock of
// the first Tensix core, which op records use, and then the registers in order.
enum SampleWord : uint32_t {
    SAMPLE_BEGIN_LO,
    SAMPLE_BEGIN_HI,
    SAMPLE_WORKER_LO,
    SAMPLE_WORKER_HI,
    SAMPLE_WORKER_CYCLES,  // from `begin` until the worker's clock arrived
    SAMPLE_CYCLES,         // from `begin` until the last value arrived
    SAMPLE_HEAD_WORDS,
};
constexpr uint32_t SAMPLE_WORDS = SAMPLE_HEAD_WORDS + SAMPLE_VALUES;
constexpr uint32_t sample_class_bytes(uint32_t words) { return (words + 3) / 4; }
constexpr uint32_t SAMPLE_ROW_BYTES = sample_class_bytes(SAMPLE_WORDS) + SAMPLE_WORDS * sizeof(uint32_t);  // at most

// A block ends when the next row may not fit, or when it has waited SAMPLE_BLOCK_CYCLES.
struct SampleBlock {
    uint32_t number;  // of the block in the sampler's lifetime
    uint32_t first;   // number of its first tick, whose page is first % pages
    uint32_t rows;
    uint32_t bytes;      // of `data` in use
    uint32_t worker_lo;  // the worker's clock at the first tick
    uint32_t worker_hi;
    uint32_t words;  // XOR of all words of its rows before the compression
    uint32_t check;  // makes the XOR of this header zero
    uint8_t data[SAMPLE_BLOCK_BYTES - 32];
};
static_assert(sizeof(SampleBlock) == SAMPLE_BLOCK_BYTES);
constexpr uint32_t SAMPLE_BLOCK_CYCLES = 10'000'000;

// A NoC address split as the hardware takes it. NoC 1 is selected by the top bit of `high`.
struct SampleTarget {
    uint32_t low;
    uint32_t high;
};
constexpr uint32_t SAMPLE_NOC_BIT = 1u << 31;

// What a tick writes to all worker cores before it reads, to choose what a debug register shows. No write when `cores`
// is 0.
struct SampleSelect {
    uint32_t low;
    uint32_t high;
    uint32_t value;
    uint32_t cores;
};

struct SamplerControl {
    // Written by the host before the launch.
    uint32_t period;  // cycles from one tick to the next
    uint32_t pages;
    uint32_t ring_low;
    uint32_t ring_high;
    uint32_t ring_blocks;
    SampleTarget worker_clock[2];  // low and high half
    uint32_t reserved[7];
    // Written by the host while the sampler runs. The sampler ends when `stop` is set, or when `alive` has not changed
    // for SAMPLER_PATIENCE cycles because the host process died.
    uint32_t stop;
    uint32_t alive;
    uint32_t reserved2[6];
    // Written by the sampler.
    uint32_t blocks;  // in DRAM
    uint32_t done;
    uint32_t reserved3[6];
    uint32_t counts[SAMPLE_PAGES];  // values in each page
    SampleSelect selects[SAMPLE_PAGES];
    SampleTarget targets[SAMPLE_PAGES][SAMPLE_VALUES];
};
static_assert(sizeof(SamplerControl) % 32 == 0);
constexpr uint32_t SAMPLER_PATIENCE = 3'000'000'000;

// The sampler's L1: the control block, one landing slot per value, and the blocks that wait for DRAM. A NoC read
// must keep the address modulo 16, so each value lands in a slot of its own at the register's offset.
constexpr uint32_t SAMPLE_SLOT_BYTES = 32;
struct SamplerMemory {
    SamplerControl control;
    uint8_t landing[SAMPLE_VALUES + 3][SAMPLE_SLOT_BYTES];  // the last three: worker clock and select value
    uint32_t previous[SAMPLE_PAGES][SAMPLE_WORDS];          // of each page, rotated
    SampleBlock staging[2];
};

}  // namespace flight_recorder
