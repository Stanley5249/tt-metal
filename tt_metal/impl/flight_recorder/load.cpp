// SPDX-FileCopyrightText: © 2026 Tenstorrent AI ULC
//
// SPDX-License-Identifier: Apache-2.0

#include "impl/flight_recorder/load.hpp"

#include <algorithm>
#include <chrono>
#include <cstddef>
#include <cstdlib>

#include <fmt/format.h>
#include <tt-logger/tt-logger.hpp>
#include <tt-metalium/host_api.hpp>
#include <tt-metalium/kernel_types.hpp>
#include <tt_stl/assert.hpp>
#include <tt-umd/soc_descriptor.hpp>

#include "device/device_impl.hpp"
#include "hostdev/flight_load.h"
#include "hostdev/flight_recorder.h"
#include "impl/context/metal_env_impl.hpp"
#include "impl/flight_recorder/recorder.hpp"
#include "impl/flight_recorder/sampler.hpp"
#include "impl/program/program_impl.hpp"
#include "impl/program/slow_dispatch.hpp"
#include "llrt/hal.hpp"
#include "llrt/tt_cluster.hpp"

namespace tt::tt_metal::flight_recorder {

using ::flight_recorder::LOAD_BANKS;
using ::flight_recorder::LoadMemory;
using ::flight_recorder::LoadTarget;
using ::flight_recorder::OpRecord;
using ::flight_recorder::Progress;
using ::flight_recorder::Staging;
using ::flight_recorder::STAGING_OFFSET;

namespace {

constexpr auto STOP_PATIENCE = std::chrono::milliseconds(500);
constexpr uint32_t READ_BYTES = 8192;  // the largest packet
constexpr uint32_t MOST_READS = 32;
constexpr uint32_t SLOT_SHIFT = 17;  // 131 us at 1 GHz

LoadTarget load_target(const CoreCoord& tile, uint64_t address) {
    const ::flight_recorder::SampleTarget t = sample_target(tile, address);
    return {.low = t.low, .high = t.high};
}

}  // namespace

double load_mb() {
    const char* text = std::getenv("TT_METAL_FLIGHT_RECORDER_LOAD");
    return level() != 0 && text != nullptr ? std::strtod(text, nullptr) : 0;
}

Loaders::Loaders(
    Recorder& recorder,
    MetalEnvImpl& env,
    Device& device,
    uint8_t opening,
    const std::vector<CoreCoord>& cores,
    uint64_t address,
    uint64_t bytes) :
    cluster_(env.get_cluster()), chip_(device.id()) {
    TT_FATAL(cluster_.arch() == tt::ARCH::WORMHOLE_B0, "The flight recorder adds load only on Wormhole");
    const metal_SocDescriptor& soc = cluster_.get_soc_desc(chip_);
    TT_FATAL(
        !cores.empty() && soc.get_num_dram_views() == LOAD_BANKS,
        "TT_METAL_FLIGHT_RECORDER_LOAD needs idle Ethernet cores and {} DRAM banks on chip {}",
        LOAD_BANKS,
        chip_);
    memory_ = env.get_hal().get_dev_addr(HalProgrammableCoreType::IDLE_ETH, HalL1MemAddrType::UNRESERVED);
    memory_ = (memory_ + 31) / 32 * 32;
    const uint64_t replays = env.get_hal().get_dev_addr(HalProgrammableCoreType::TENSIX, HalL1MemAddrType::PROFILER) +
                             STAGING_OFFSET + offsetof(Staging<sizeof(OpRecord)>, progress) + offsetof(Progress, replay);
    const CoreCoord worker = device.virtual_core_from_logical_core({0, 0}, CoreType::WORKER);
    for (size_t i = 0; i < cores.size(); i++) {
        Loader& loader = loaders_.emplace_back();
        loader.virtual_core = device.virtual_core_from_logical_core(cores[i], CoreType::ETH);
        auto memory = std::make_unique<LoadMemory>();
        memory->slot_shift = SLOT_SHIFT;
        memory->reads = static_cast<uint32_t>(load_mb() * 1e6 / READ_BYTES / static_cast<double>(cores.size()));
        memory->read_bytes = READ_BYTES;
        memory->most = MOST_READS;
        memory->span = static_cast<uint32_t>(bytes / READ_BYTES * READ_BYTES);
        memory->first = static_cast<uint32_t>(i * LOAD_BANKS / cores.size());
        memory->replays = load_target(worker, replays);
        for (uint32_t bank = 0; bank < LOAD_BANKS; bank++) {
            memory->banks[bank] = load_target(
                soc.get_preferred_worker_core_for_dram_view(static_cast<int>(bank), 0),
                address + soc.get_address_offset(static_cast<int>(bank)));
        }
        cluster_.write_core(memory.get(), sizeof(LoadMemory), tt_cxy_pair(chip_, loader.virtual_core), memory_);
        cluster_.l1_barrier(chip_);

        loader.program = std::make_unique<Program>(CreateProgram());
        CreateKernel(
            *loader.program,
            "tt_metal/impl/flight_recorder/kernels/load.cpp",
            cores[i],
            EthernetConfig{
                .eth_mode = Eth::IDLE,
                .noc = NOC::NOC_0,
                .processor = DataMovementProcessor::RISCV_0,
                .named_compile_args = {{"memory", static_cast<uint32_t>(memory_)}}});
        loader.program->impl().compile(&device, /*force_slow_dispatch=*/true);
        slow_dispatch::LaunchProgramAsync(device, *loader.program, /*force_slow_dispatch=*/true);
    }
    recorder.define(fmt::format(
        R"({{"kind":"load","opening":{},"chip":{},"cores":{},"burst_mb":{},"slot_shift":{}}})",
        opening,
        chip_,
        cores.size(),
        load_mb(),
        SLOT_SHIFT));
}

Loaders::~Loaders() {
    const auto address = [&](size_t field) { return memory_ + field; };
    for (const Loader& loader : loaders_) {
        const uint32_t stop = 1;
        cluster_.write_core(
            &stop, sizeof(stop), tt_cxy_pair(chip_, loader.virtual_core), address(offsetof(LoadMemory, stop)));
    }
    const auto deadline = std::chrono::steady_clock::now() + STOP_PATIENCE;
    for (const Loader& loader : loaders_) {
        uint32_t done = 0;
        while (done == 0) {
            cluster_.read_core(
                &done, sizeof(done), tt_cxy_pair(chip_, loader.virtual_core), address(offsetof(LoadMemory, done)));
            if (done == 0 && std::chrono::steady_clock::now() > deadline) {
                log_warning(tt::LogMetal, "Flight recorder: a loader on chip {} did not stop", chip_);
                break;
            }
        }
    }
}

void Loaders::keep_alive() {
    alive_++;
    for (const Loader& loader : loaders_) {
        cluster_.write_core(
            &alive_, sizeof(alive_), tt_cxy_pair(chip_, loader.virtual_core), memory_ + offsetof(LoadMemory, alive));
    }
}

}  // namespace tt::tt_metal::flight_recorder
