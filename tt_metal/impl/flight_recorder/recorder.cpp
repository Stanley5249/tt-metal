// SPDX-FileCopyrightText: © 2026 Tenstorrent AI ULC
//
// SPDX-License-Identifier: Apache-2.0

#include "impl/flight_recorder/recorder.hpp"

#include <memory>
#include <vector>

#include "device/device_impl.hpp"
#include "impl/flight_recorder/chip_drain.hpp"
#include "impl/flight_recorder/process.hpp"

namespace tt::tt_metal::flight_recorder {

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
    recorder->sampler().reset(devices.size());
    for (Device* device : devices) {
        drains().push_back(std::make_unique<ChipDrain>(*recorder, env, *device, drains().size()));
    }
}

void stop_devices() { drains().clear(); }

}  // namespace tt::tt_metal::flight_recorder
