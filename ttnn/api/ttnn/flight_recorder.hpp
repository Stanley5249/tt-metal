// SPDX-FileCopyrightText: © 2026 Tenstorrent AI ULC
//
// SPDX-License-Identifier: Apache-2.0

#pragma once

#include <string>
#include <utility>
#include <vector>

#include <tt-metalium/experimental/flight_recorder.hpp>
#include <tt-metalium/experimental/inspector.hpp>
#include <tt-metalium/mesh_device.hpp>
#include <tt-metalium/mesh_workload.hpp>
#include <tt_stl/reflection.hpp>

#include "ttnn/tensor/tensor.hpp"

namespace ttnn::flight_recorder {

namespace metal = tt::tt_metal::experimental::flight_recorder;

struct OpDescription {
    std::string name;
    std::vector<std::pair<std::string, std::string>> attributes;
    std::vector<Tensor> inputs;
    std::vector<Tensor> outputs;
};

// Writes the one {"kind": "op"} definition line that later "op" events refer to by program number.
void define_op(
    uint64_t number, const OpDescription& op, const tt::tt_metal::Program& program, distributed::MeshDevice& device);

// Records one enqueued op: args are the runtime id that device records carry, the program number, the trace id
// plus one while a trace is captured, and whether the program cache hit.
// Writes the state of each memory's allocator, at most once in 50 ms.
void sample_memory(const distributed::MeshDevice& device);

template <typename Attributes, typename TensorArgs, typename TensorReturn>
void record_op(
    std::string_view name,
    uint64_t start_ns,
    uint32_t runtime_id,
    bool cache_hit,
    tt::tt_metal::distributed::MeshWorkload& workload,
    distributed::MeshDevice& device,
    tt::tt_metal::distributed::MeshCommandQueue& queue,
    const Attributes& attributes,
    const TensorArgs& tensor_args,
    const TensorReturn& tensor_return) {
    sample_memory(device);
    const auto trace = tt::tt_metal::experimental::inspector::GetCurrentMeshTraceId(queue);
    const uint64_t end_ns = metal::now_ns();
    for (const auto& [range, program] : workload.get_programs()) {
        const auto [number, first] = metal::number_program(program);
        if (first) {
            OpDescription op{.name = std::string(name)};
            for (auto&& [key, value] : ttsl::reflection::get_attributes(attributes)) {
                op.attributes.emplace_back(fmt::format("{}", key), fmt::format("{}", value));
            }
            ttsl::reflection::visit_object_of_type<Tensor>(
                [&](const Tensor& tensor) { op.inputs.push_back(tensor); }, tensor_args);
            ttsl::reflection::visit_object_of_type<Tensor>(
                [&](const Tensor& tensor) { op.outputs.push_back(tensor); }, tensor_return);
            define_op(number, op, program, device);
        }
        metal::span("op", start_ns, end_ns, {runtime_id, number, trace ? **trace + 1 : 0, cache_hit});
    }
}

}  // namespace ttnn::flight_recorder
