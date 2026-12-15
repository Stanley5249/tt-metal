// SPDX-FileCopyrightText: © 2026 Tenstorrent AI ULC
//
// SPDX-License-Identifier: Apache-2.0

#include "flight_recorder.hpp"

#include <nanobind/nanobind.h>
#include <nanobind/stl/array.h>
#include <nanobind/stl/string_view.h>

#include <tt-metalium/experimental/flight_recorder.hpp>

namespace nb = nanobind;

namespace ttnn::flight_recorder {

void py_module(nb::module_& mod) {
    namespace metal = tt::tt_metal::experimental::flight_recorder;
    mod.def("enabled", &metal::enabled, "Whether TT_METAL_FLIGHT_RECORDER names a directory for this process.");
    mod.def("now_ns", &metal::now_ns, "The recorder's clock, which is time.monotonic_ns().");
    mod.def(
        "span",
        &metal::span,
        nb::arg("name"),
        nb::arg("start_ns"),
        nb::arg("end_ns"),
        nb::arg("args") = metal::Args{},
        nb::arg("text") = "",
        "Records work that ran from start_ns to end_ns. `text` should be a small JSON object.");
    mod.def(
        "instant",
        &metal::instant,
        nb::arg("name"),
        nb::arg("args") = metal::Args{},
        nb::arg("text") = "",
        "Records a moment.");
    mod.def("counter", &metal::counter, nb::arg("name"), nb::arg("value"), "Records a value that changes over time.");
}

}  // namespace ttnn::flight_recorder
