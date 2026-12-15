// SPDX-FileCopyrightText: © 2026 Tenstorrent AI ULC
//
// SPDX-License-Identifier: Apache-2.0

#include "impl/flight_recorder/recorder.hpp"

#include <memory>

#include <tt-metalium/experimental/flight_recorder.hpp>
#include <tt_stl/assert.hpp>

#include "device/device_impl.hpp"
#include "impl/context/metal_env_impl.hpp"
#include "impl/flight_recorder/chip_drain.hpp"
#include "impl/flight_recorder/process.hpp"
#include "impl/program/program_impl.hpp"
#include "impl/trace/trace_node.hpp"
#include "llrt/rtoptions.hpp"

namespace tt::tt_metal::flight_recorder {

namespace events = experimental::flight_recorder;

namespace {

std::vector<std::unique_ptr<ChipDrain>>& drains() {
    static auto* const value = new std::vector<std::unique_ptr<ChipDrain>>();
    return *value;
}

}  // namespace

void start_devices(MetalEnvImpl& env, const std::vector<Device*>& devices) {
    Recorder* recorder = Recorder::get();
    if (recorder == nullptr || !drains().empty()) {
        return;
    }
    const auto& options = env.get_rtoptions();
    TT_FATAL(
        !options.get_profiler_enabled() && !options.get_streaming_profiler_enabled() &&
            !options.get_profiler_noc_events_enabled(),
        "TT_METAL_FLIGHT_RECORDER uses the L1 and DRAM regions of the device profilers: turn the other one off");
    recorder->sampler().reset(devices.size());
    const uint8_t opening = recorder->next_opening();
    for (Device* device : devices) {
        drains().push_back(std::make_unique<ChipDrain>(*recorder, env, *device, drains().size(), opening));
    }
}

void stop_devices() { drains().clear(); }

void buffer_event(
    std::string_view event, BufferType type, uint64_t address, uint64_t size, const AllocatorImpl* allocator) {
    if (events::enabled()) {
        events::instant(event, {static_cast<uint64_t>(type), address, size, reinterpret_cast<uintptr_t>(allocator)});
    }
}

void trace_recorded(const std::vector<TraceNode*>& nodes, uint32_t ring_bytes) {
    if (!events::enabled()) {
        return;
    }
    events::instant("trace.ring", {ring_bytes});
    for (const TraceNode* node : nodes) {
        const auto& dispatch = node->dispatch_metadata;
        uint64_t sent = 0;
        for (size_t core_type = 0; dispatch.send_binary && core_type < dispatch.binary_kernel_config_addrs.size();
             core_type++) {
            sent += node->program->get_program_config(core_type).kernel_text_size;
        }
        const bool stalls = dispatch.stall_first || dispatch.stall_before_program;
        events::instant(
            "trace.launch", {node->program_runtime_id, sent, node->num_workers, stalls ? dispatch.sync_count : 0});
    }
}

}  // namespace tt::tt_metal::flight_recorder
