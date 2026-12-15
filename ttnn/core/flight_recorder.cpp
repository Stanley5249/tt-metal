// SPDX-FileCopyrightText: © 2026 Tenstorrent AI ULC
//
// SPDX-License-Identifier: Apache-2.0

#include "ttnn/flight_recorder.hpp"

#include <atomic>
#include <set>

#include <enchantum/enchantum.hpp>
#include <fmt/format.h>
#include <nlohmann/json.hpp>
#include <tt-metalium/allocator.hpp>
#include <tt-metalium/experimental/op_profiler_support.hpp>

namespace ttnn::flight_recorder {

namespace {

// generic_op prints every runtime argument; the start of the text identifies the op well enough.
constexpr size_t MAX_ATTRIBUTE = 1000;

nlohmann::json describe(const Tensor& tensor) {
    nlohmann::json result;
    const auto& logical = tensor.logical_shape();
    result["shape"] = std::vector<uint32_t>(logical.cbegin(), logical.cend());
    result["dtype"] = enchantum::to_string(tensor.dtype());
    result["layout"] = enchantum::to_string(tensor.layout());
    if (tensor.storage_type() == StorageType::DEVICE) {
        const auto& memory = tensor.memory_config();
        result["buffer"] = enchantum::to_string(memory.buffer_type());
        result["memory_layout"] = enchantum::to_string(memory.memory_layout());
    }
    return result;
}

}  // namespace

void define_op(
    uint64_t number, const OpDescription& op, const tt::tt_metal::Program& program, distributed::MeshDevice& device) {
    nlohmann::json line;
    line["kind"] = "op";
    line["program"] = number;
    line["name"] = op.name;
    line["cores"] = metal::tensix_cores(program);
    auto& attributes = line["attributes"] = nlohmann::json::object();
    for (const auto& [name, value] : op.attributes) {
        attributes[name] = value.substr(0, MAX_ATTRIBUTE);
    }
    line["inputs"] = nlohmann::json::array();
    for (const Tensor& tensor : op.inputs) {
        line["inputs"].push_back(describe(tensor));
    }
    line["outputs"] = nlohmann::json::array();
    for (const Tensor& tensor : op.outputs) {
        line["outputs"].push_back(describe(tensor));
    }
    std::set<std::pair<std::string, std::string>> kernels;
    for (const auto& kernel : tt::tt_metal::experimental::collect_kernel_meta(program, device)) {
        kernels.emplace(
            kernel.source,
            kernel.math_fidelity ? enchantum::to_string(*kernel.math_fidelity)
                                 : enchantum::to_string(kernel.processor_class));
    }
    line["kernels"] = kernels;
    metal::define(line.dump(-1, ' ', false, nlohmann::json::error_handler_t::replace));
}

void sample_memory(const distributed::MeshDevice& device) {
    constexpr uint64_t INTERVAL_NS = 50'000'000;
    static std::atomic<uint64_t> last = 0;
    const uint64_t now = metal::now_ns();
    uint64_t before = last.load(std::memory_order_relaxed);
    if (now - before < INTERVAL_NS || !last.compare_exchange_strong(before, now, std::memory_order_relaxed)) {
        return;
    }
    using tt::tt_metal::BufferType;
    for (const BufferType type : {BufferType::DRAM, BufferType::L1, BufferType::L1_SMALL, BufferType::TRACE}) {
        const auto state = device.allocator()->get_statistics(type);
        metal::instant(
            "memory.state",
            {static_cast<uint64_t>(type),
             state.total_allocated_bytes,
             state.largest_free_block_bytes,
             state.total_allocatable_size_bytes});
    }
}

}  // namespace ttnn::flight_recorder
