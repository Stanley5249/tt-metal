// SPDX-FileCopyrightText: © 2026 Tenstorrent AI ULC
//
// SPDX-License-Identifier: Apache-2.0

#include "impl/flight_recorder/recorder.hpp"

#include <fcntl.h>
#include <sys/syscall.h>
#include <unistd.h>

#include <algorithm>
#include <bit>
#include <ctime>
#include <limits>
#include <memory>

#include <fmt/format.h>
#include <nlohmann/json.hpp>
#include <tt-logger/tt-logger.hpp>
#include <tt-metalium/experimental/flight_recorder.hpp>
#include <tt-metalium/program.hpp>
#include <tt_stl/assert.hpp>

#include "device/device_impl.hpp"
#include "impl/context/metal_context.hpp"
#include "impl/context/metal_env_impl.hpp"
#include "impl/flight_recorder/chip_reader.hpp"
#include "impl/flight_recorder/sampler.hpp"
#include "impl/kernels/kernel.hpp"
#include "impl/program/dispatch.hpp"
#include "impl/program/program_impl.hpp"
#include "impl/trace/trace_node.hpp"
#include "llrt/hal.hpp"
#include "llrt/rtoptions.hpp"
#include "tt_metal/jit_build/build_env_manager.hpp"

namespace tt::tt_metal::flight_recorder {

namespace {

constexpr size_t SMALL_FILE = 64 << 10;
constexpr size_t EVENT_FILE = 2 << 20;
constexpr uint32_t EVENT_FILES = 4;      // for each of the two event streams
constexpr size_t RECORD_FILE = 8 << 20;  // readers make one Parquet file of each
// Request ids and other texts that never repeat must not grow the process, so the table starts over at this size. A
// text that returns later gets a second number, which readers resolve like any other.
constexpr size_t REMEMBERED_STRINGS = 1 << 16;

uint64_t env_number(const char* name, uint64_t fallback) {
    const char* value = std::getenv(name);
    return value != nullptr && *value != '\0' ? std::strtoull(value, nullptr, 10) : fallback;
}

ReadPolicy parse_policy(std::string_view share, double slow) {
    ReadPolicy policy{.automatic = share.empty() || share == "auto", .slow = slow};
    if (policy.automatic || share == "all") {
        return policy;
    }
    policy.level = ReadPolicy::NEVER;
    if (share != "none") {
        const uint64_t parts =
            share.starts_with("1/") ? std::strtoull(std::string(share.substr(2)).c_str(), nullptr, 10) : 0;
        TT_FATAL(
            std::has_single_bit(parts),
            "TT_METAL_FLIGHT_RECORDER_READ must be auto, all, none or 1/N with a power of two, not {}",
            share);
        policy.level = std::countr_zero(parts);
    }
    return policy;
}

std::vector<std::unique_ptr<ChipReader>>& readers() {
    static auto* const value = new std::vector<std::unique_ptr<ChipReader>>();
    return *value;
}

}  // namespace

ReadPolicy ReadPolicy::from_environment() {
    const char* share = std::getenv("TT_METAL_FLIGHT_RECORDER_READ");
    const char* slow = std::getenv("TT_METAL_FLIGHT_RECORDER_SLOW");
    return parse_policy(share != nullptr ? share : "", slow != nullptr ? std::strtod(slow, nullptr) : 0);
}

Recorder* Recorder::get() {
    static Recorder* const recorder = []() -> Recorder* {
        if (level() == 0) {
            return nullptr;
        }
        const auto directory =
            std::filesystem::path(std::getenv("TT_METAL_FLIGHT_RECORDER")) / fmt::format("{}", getpid());
        std::filesystem::create_directories(directory);
        auto* created = new Recorder(directory, env_number("TT_METAL_FLIGHT_RECORDER_BUFFER_MB", 64) << 20);
        std::atexit([] { std::ranges::for_each(get()->streams, &StreamWriter::close); });
        return created;
    }();
    return recorder;
}

Recorder::Recorder(const std::filesystem::path& directory, size_t buffer_bytes) :
    bytes_per_second(env_number("TT_METAL_FLIGHT_RECORDER_MBPS", 4) * 1'000'000),
    halving_bytes(env_number("TT_METAL_FLIGHT_RECORDER_HALVING_MB", 0) * 1'000'000),
    policy(ReadPolicy::from_environment()),
    definitions_(open((directory / "definitions.jsonl").c_str(), O_WRONLY | O_CREAT | O_APPEND | O_CLOEXEC, 0600)),
    records(
        directory / "records",
        level() > 1 ? sizeof(WaitsRow) : sizeof(RecordRow),
        level() > 1 ? WaitsRow::COLUMNS : RecordRow::COLUMNS,
        RECORD_FILE,
        std::max<uint32_t>(buffer_bytes / RECORD_FILE, 2)),
    replays(directory / "replays", SMALL_FILE, 8),
    clocks(directory / "clocks", SMALL_FILE, 8),
    events(directory / "events", EVENT_FILE, EVENT_FILES),
    captures(directory / "captures", EVENT_FILE, EVENT_FILES),
    telemetry(directory / "telemetry", SMALL_FILE, 8),
    samples(directory / "samples", RECORD_FILE, std::max<uint32_t>(buffer_bytes / RECORD_FILE, 2)),
    reads(directory / "reads", SMALL_FILE, 8) {
    TT_FATAL(definitions_ >= 0, "The flight recorder cannot write to {}", directory.string());
}

uint32_t Recorder::string(std::string_view text) {
    std::scoped_lock lock(mutex_);
    if (auto it = strings_.find(text); it != strings_.end()) {
        return it->second;
    }
    if (strings_.size() >= REMEMBERED_STRINGS) {
        strings_.clear();
    }
    const uint32_t number = next_string_++;
    strings_.emplace(text, number);
    const nlohmann::json line{{"kind", "string"}, {"id", number}, {"text", text}};
    append(line.dump(-1, ' ', false, nlohmann::json::error_handler_t::replace));
    return number;
}

void Recorder::define(std::string_view line) {
    std::scoped_lock lock(mutex_);
    append(line);
}

bool Recorder::is_new(uint64_t program) {
    std::scoped_lock lock(mutex_);
    return programs_.insert(program).second;
}

void Recorder::append(std::string_view line) {
    const std::string text = fmt::format("{}\n", line);
    if (::write(definitions_, text.data(), text.size()) != static_cast<ssize_t>(text.size())) {
        log_warning(tt::LogMetal, "Flight recorder: a definition was not written, so later events may lack names");
    }
}

void start_devices(MetalEnvImpl& env, const std::vector<Device*>& devices) {
    Recorder* recorder = Recorder::get();
    if (recorder == nullptr || !readers().empty()) {
        return;
    }
    const auto& options = env.get_rtoptions();
    TT_FATAL(
        !options.get_profiler_enabled() && !options.get_streaming_profiler_enabled() &&
            !options.get_profiler_noc_events_enabled(),
        "TT_METAL_FLIGHT_RECORDER uses the L1 and DRAM regions of the device profilers: turn the other one off");
    recorder->replays_submitted = 0;
    const uint8_t opening = recorder->openings++;
    for (Device* device : devices) {
        readers().push_back(std::make_unique<ChipReader>(*recorder, env, *device, opening));
    }
}

void stop_devices() { readers().clear(); }

void buffer_event(
    std::string_view event, BufferType type, uint64_t address, uint64_t size, const AllocatorImpl* allocator) {
    experimental::flight_recorder::instant(
        event, {static_cast<uint64_t>(type), address, size, reinterpret_cast<uintptr_t>(allocator)});
}

namespace {

// A sampled program counter minus `address` is an offset into the code of the ELF file.
void define_code(IDevice& device, const TraceNode& node) {
    auto& metal = MetalContext::instance();
    const uint32_t tensix = metal.hal().get_programmable_core_type_index(HalProgrammableCoreType::TENSIX);
    if (node.dispatch_metadata.binary_kernel_config_addrs.size() <= tensix) {
        return;
    }
    const uint32_t base = node.dispatch_metadata.binary_kernel_config_addrs[tensix].addr -
                          node.program->get_program_config(tensix).kernel_text_offset;
    const JitBuildEnv& build = metal.build_env_manager().get_device_build_env(device.build_id()).build_env;
    for (const auto& group : node.program->get_kernel_groups(tensix)) {
        const auto sizes = group->launch_msg.view().kernel_config().kernel_text_size();
        std::string code;
        for (const KernelHandle handle : group->kernel_ids) {
            const std::vector<std::string> files =
                node.program->get_kernel(program_dispatch::get_device_local_kernel_handle(handle))
                    ->elf_paths_by_processor_index(device, build.get_out_kernel_root_path());
            for (size_t risc = 0; risc < files.size(); risc++) {
                if (!files[risc].empty()) {
                    code += fmt::format(
                        R"({}{{"risc":{},"address":{},"size":{},"elf":"{}"}})",
                        code.empty() ? "" : ",",
                        risc,
                        base + group->kernel_text_offsets[risc],
                        static_cast<uint32_t>(sizes[risc]),
                        files[risc]);
                }
            }
        }
        for (const CoreRange& range : group->core_ranges.ranges()) {
            Recorder::get()->define(fmt::format(
                R"({{"kind":"code","program":{},"area":[{},{},{},{}],"code":[{}]}})",
                node.program_runtime_id,
                range.start_coord.x,
                range.start_coord.y,
                range.end_coord.x,
                range.end_coord.y,
                code));
        }
    }
}

}  // namespace

void trace_recorded(IDevice& device, const std::vector<TraceNode*>& nodes) {
    if (level() == 0) {
        return;
    }
    if (is_sampled("pc")) {
        // Readers need the compiler's addr2line.
        const JitBuildEnv& build =
            MetalContext::instance().build_env_manager().get_device_build_env(device.build_id()).build_env;
        Recorder::get()->define(nlohmann::json{{"kind", "compiler"}, {"path", build.get_gpp()}}.dump());
    }
    for (const TraceNode* node : nodes) {
        const auto& dispatch = node->dispatch_metadata;
        uint64_t sent = 0;
        for (size_t core_type = 0; dispatch.send_binary && core_type < dispatch.binary_kernel_config_addrs.size();
             core_type++) {
            sent += node->program->get_program_config(core_type).kernel_text_size;
        }
        experimental::flight_recorder::instant("trace.launch", {node->program_runtime_id, sent});
        if (is_sampled("pc")) {
            define_code(device, *node);
        }
    }
}

}  // namespace tt::tt_metal::flight_recorder

namespace tt::tt_metal::experimental::flight_recorder {

namespace impl = tt::tt_metal::flight_recorder;

bool enabled() { return impl::level() != 0; }

uint64_t now_ns() {
    timespec now{};
    clock_gettime(CLOCK_MONOTONIC, &now);
    return (static_cast<uint64_t>(now.tv_sec) * 1'000'000'000) + now.tv_nsec;
}

void span(std::string_view name, uint64_t start_ns, uint64_t end_ns, const Args& args, std::string_view text) {
    impl::Recorder* recorder = impl::Recorder::get();
    if (recorder == nullptr) {
        return;
    }
    thread_local const auto thread = static_cast<uint32_t>(syscall(SYS_gettid));
    impl::EventRow row{
        .start_ns = start_ns,
        .end_ns = end_ns,
        .thread = thread,
        .name = recorder->string(name),
        .text = recorder->string(text)};
    std::copy(args.begin(), args.end(), row.args);
    // What happens around the capture of a trace explains every later replay, so it goes to a stream of its own that
    // readers keep. A span is written when it ends, so one that encloses a capture arrives after it.
    static std::atomic<uint64_t> captured_until = 0;
    if (name == "trace.begin") {
        captured_until = std::numeric_limits<uint64_t>::max();
    }
    (start_ns <= captured_until ? recorder->captures : recorder->events).append(row);
    if (name == "trace.end") {
        captured_until = end_ns;
    }
}

void instant(std::string_view name, const Args& args, std::string_view text) {
    if (enabled()) {
        const uint64_t now = now_ns();
        span(name, now, now, args, text);
    }
}

void define(std::string_view json_line) {
    if (impl::Recorder* recorder = impl::Recorder::get()) {
        recorder->define(json_line);
    }
}

void replay_submitted(uint64_t buffer) {
    if (impl::Recorder* recorder = impl::Recorder::get()) {
        const uint64_t replay = ++recorder->replays_submitted;
        recorder->replay_buffers[replay % recorder->replay_buffers.size()] = buffer;
        instant("trace.submit", {replay, buffer});
    }
}

ProgramNumber number_program(const Program& program) {
    const uint64_t number = program.impl().get_id();
    impl::Recorder* recorder = impl::Recorder::get();
    return {.number = number, .first = recorder != nullptr && recorder->is_new(number)};
}

uint32_t tensix_cores(const Program& program) {
    const uint32_t index =
        MetalContext::instance().hal().get_programmable_core_type_index(HalProgrammableCoreType::TENSIX);
    return static_cast<uint32_t>(program.impl().logical_cores().at(index).size());
}

}  // namespace tt::tt_metal::experimental::flight_recorder
