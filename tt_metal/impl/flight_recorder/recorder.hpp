// SPDX-FileCopyrightText: © 2026 Tenstorrent AI ULC
//
// SPDX-License-Identifier: Apache-2.0

#pragma once

#include <vector>

namespace tt::tt_metal {

class Device;
class MetalEnvImpl;

namespace flight_recorder {

// Starts one drain thread per chip. Runs after worker firmware boots, which clears the control blocks.
void start_devices(MetalEnvImpl& env, const std::vector<Device*>& devices);

// Reads what the chips still hold, then stops the threads. Runs while the cluster can still reach the chips.
void stop_devices();

}  // namespace flight_recorder
}  // namespace tt::tt_metal
