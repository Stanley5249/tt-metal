// SPDX-FileCopyrightText: © 2026 Tenstorrent AI ULC
//
// SPDX-License-Identifier: Apache-2.0

#pragma once

// Layout shared by the flight recorder's load generator (impl/flight_recorder/kernels/load.cpp) and its host side
// (impl/flight_recorder/load.hpp). A loader is an idle Ethernet core that reads DRAM and throws the data away, so a
// recording shows what a burst of extra reads costs, and at which point of which op. The workload computes the same
// results with and without it.
//
// Each trace replay is cut into slots of 2^slot_shift cycles from its start on the first worker core, shifted by
// load_shift(), and load_kind() says which kind of burst starts with a slot. Chips that replay the same trace together
// get the same bursts, and a replay meets the same ones in every run. Before the first replay there are none. A reader
// of the recording can compute the same functions.

#include <cstdint>

namespace flight_recorder {

constexpr uint32_t LOAD_BANKS = 12;
// A bulk burst keeps many reads on their way, as a kernel does that asks for all it needs at once, so the reads of the
// workload wait behind it. A gentle one keeps a single read per loader on its way.
constexpr uint32_t LOAD_GENTLE = 1;
constexpr uint32_t LOAD_BULK = 2;

constexpr uint32_t load_hash(uint32_t x) {
    x *= 2654435761u;
    x ^= x >> 15;
    x *= 2246822519u;
    x ^= x >> 13;
    return x;
}

// Cycles that the slots of a replay begin before it, below a slot.
constexpr uint32_t load_shift(uint32_t replay, uint32_t slot_shift) { return load_hash(~replay) >> (32 - slot_shift); }

// 0 in seven of eight slots, else LOAD_GENTLE or LOAD_BULK.
constexpr uint32_t load_kind(uint32_t replay, uint32_t slot) {
    const uint32_t part = load_hash(replay << 12 ^ slot) >> 28;
    return part < 14 ? 0 : part - 13;
}

struct LoadTarget {
    uint32_t low;
    uint32_t high;  // as in SampleTarget, without the NoC bit
};

struct LoadMemory {
    // Written by the host before the launch.
    uint32_t slot_shift;
    uint32_t reads;        // of a burst
    uint32_t read_bytes;   // of one read, at most one NoC packet
    uint32_t most;         // reads on their way at once in a bulk burst
    uint32_t span;         // bytes of each bank that are read in turn
    uint32_t first;        // where this loader begins, so that loaders do not meet
    LoadTarget replays;  // trace replays that the first worker core has seen
    LoadTarget banks[LOAD_BANKS];
    // Written by the host while the loader runs, as for a sampler.
    uint32_t stop;
    uint32_t alive;
    // Written by the loader.
    uint32_t done;
    uint32_t reserved[3];
    alignas(32) uint8_t seen[32];
    alignas(32) uint8_t landing[8192];  // every read lands here
};

}  // namespace flight_recorder
