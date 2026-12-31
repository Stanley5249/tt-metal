// SPDX-FileCopyrightText: © 2026 Tenstorrent AI ULC
//
// SPDX-License-Identifier: Apache-2.0

#include "ttnn/flight_recorder.hpp"

#include <set>

#include <enchantum/enchantum.hpp>
#include <fmt/format.h>
#include <fmt/ranges.h>
#include <nlohmann/json.hpp>
#include <tt-metalium/experimental/op_profiler_support.hpp>

namespace ttnn::flight_recorder {

namespace {

// generic_op prints every runtime argument; the start of the text identifies the op well enough.
constexpr size_t MAX_ATTRIBUTE = 1000;

// Writes tensors as "1x1x32x32:BFLOAT16@L1".
std::string describe(const std::vector<Tensor>& tensors) {
    std::vector<std::string> texts;
    for (const Tensor& tensor : tensors) {
        const auto& shape = tensor.logical_shape();
        const bool on_device = tensor.storage_type() == StorageType::DEVICE;
        texts.push_back(
            fmt::format(
                "{}:{}{}{}",
                fmt::join(shape.cbegin(), shape.cend(), "x"),
                enchantum::to_string(tensor.dtype()),
                on_device ? "@" : "",
                on_device ? enchantum::to_string(tensor.memory_config().buffer_type()) : ""));
    }
    return fmt::format("{}", fmt::join(texts, " "));
}

}  // namespace

void define_op(
    uint64_t number,
    std::string_view name,
    const std::map<std::string, std::string>& attributes,
    const std::vector<Tensor>& inputs,
    const std::vector<Tensor>& outputs,
    const tt::tt_metal::Program& program,
    tt::tt_metal::distributed::MeshDevice& device) {
    auto texts = nlohmann::json::object();
    for (const auto& [key, value] : attributes) {
        texts[key] = value.substr(0, MAX_ATTRIBUTE);
    }
    std::set<std::pair<std::string, std::string>> kernels;
    for (const auto& kernel : tt::tt_metal::experimental::collect_kernel_meta(program, device)) {
        kernels.emplace(
            kernel.source,
            kernel.math_fidelity ? enchantum::to_string(*kernel.math_fidelity)
                                 : enchantum::to_string(kernel.processor_class));
    }
    const nlohmann::json line{
        {"kind", "op"},
        {"program", number},
        {"name", name},
        {"cores", metal::tensix_cores(program)},
        {"attributes", texts},
        {"inputs", describe(inputs)},
        {"outputs", describe(outputs)},
        {"kernels", kernels}};
    metal::define(line.dump(-1, ' ', false, nlohmann::json::error_handler_t::replace));
}

}  // namespace ttnn::flight_recorder
