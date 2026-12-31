// SPDX-FileCopyrightText: © 2026 Tenstorrent AI ULC
//
// SPDX-License-Identifier: Apache-2.0

#pragma once

#include <map>
#include <string>
#include <vector>

#include <tt-metalium/experimental/flight_recorder.hpp>
#include <tt-metalium/experimental/inspector.hpp>
#include <tt-metalium/mesh/mesh_device.hpp>
#include <tt-metalium/workload/mesh_workload.hpp>
#include <tt_stl/reflection.hpp>

#include "ttnn/tensor/tensor.hpp"

namespace ttnn::flight_recorder {

namespace metal = tt::tt_metal::experimental::flight_recorder;

// Writes the one {"kind": "op"} definition line that later "op" events refer to by program number.
void define_op(
    uint64_t number,
    std::string_view name,
    const std::map<std::string, std::string>& attributes,
    const std::vector<Tensor>& inputs,
    const std::vector<Tensor>& outputs,
    const tt::tt_metal::Program& program,
    tt::tt_metal::distributed::MeshDevice& device);

// Records one enqueued op: args are the runtime id that device records carry, the program number, the trace id
// plus one while a trace is captured, and whether the program cache hit.
template <typename Attributes, typename TensorArgs, typename TensorReturn>
void record_op(
    std::string_view name,
    uint64_t start_ns,
    uint32_t runtime_id,
    bool cache_hit,
    tt::tt_metal::distributed::MeshWorkload& workload,
    tt::tt_metal::distributed::MeshDevice& device,
    tt::tt_metal::distributed::MeshCommandQueue& queue,
    const Attributes& attributes,
    const TensorArgs& tensor_args,
    const TensorReturn& tensor_return) {
    const auto trace = tt::tt_metal::experimental::inspector::GetCurrentMeshTraceId(queue);
    const uint64_t end_ns = metal::now_ns();
    for (const auto& [range, program] : workload.get_programs()) {
        const auto [number, first] = metal::number_program(program);
        if (first) {
            std::map<std::string, std::string> texts;
            for (auto&& [key, value] : ttsl::reflection::get_attributes(attributes)) {
                texts.emplace(fmt::format("{}", key), fmt::format("{}", value));
            }
            const auto tensors = [](const auto& object) {
                std::vector<Tensor> found;
                ttsl::reflection::visit_object_of_type<Tensor>(
                    [&](const Tensor& tensor) { found.push_back(tensor); }, object);
                return found;
            };
            define_op(number, name, texts, tensors(tensor_args), tensors(tensor_return), program, device);
        }
        metal::span("op", start_ns, end_ns, {runtime_id, number, trace ? **trace + 1 : 0, cache_hit});
    }
}

}  // namespace ttnn::flight_recorder
