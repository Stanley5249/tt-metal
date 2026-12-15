// SPDX-FileCopyrightText: © 2026 Tenstorrent AI ULC
//
// SPDX-License-Identifier: Apache-2.0

#pragma once

// What the rest of tt-metal calls. See tt-metalium/experimental/flight_recorder.hpp for events.

#include <cstdint>
#include <cstdlib>
#include <string_view>
#include <vector>

#include <tt-metalium/buffer_types.hpp>

namespace tt::tt_metal {
class AllocatorImpl;
class Device;
class MetalEnvImpl;
struct TraceNode;

namespace flight_recorder {

// 0: off, 1: op times and engine counters, 2: also what the data movement kernels waited for.
inline uint32_t level() {
    static const uint32_t value = [] {
        const char* directory = std::getenv("TT_METAL_FLIGHT_RECORDER");
        const char* level = std::getenv("TT_METAL_FLIGHT_RECORDER_LEVEL");
        return directory == nullptr || *directory == '\0' ? 0u : level != nullptr && *level == '2' ? 2u : 1u;
    }();
    return value;
}

// Starts and stops one drain thread per chip. They do nothing when the recorder is off.
void start_devices(MetalEnvImpl& env, const std::vector<Device*>& devices);
void stop_devices();

void buffer_event(
    std::string_view event, BufferType type, uint64_t address, uint64_t size, const AllocatorImpl* allocator);

// Writes what the dispatcher will do before each launch of a trace: the kernel bytes it sends, and the workers that
// must have finished. `ring_bytes` is the L1 that holds kernels and their arguments.
void trace_recorded(const std::vector<TraceNode*>& nodes, uint32_t ring_bytes);

}  // namespace flight_recorder
}  // namespace tt::tt_metal
