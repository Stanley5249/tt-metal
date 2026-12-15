// SPDX-FileCopyrightText: © 2026 Tenstorrent AI ULC
//
// SPDX-License-Identifier: Apache-2.0

#include "impl/flight_recorder/process.hpp"

#include <fcntl.h>
#include <sys/syscall.h>
#include <unistd.h>

#include <algorithm>
#include <bit>
#include <cstdlib>
#include <ctime>

#include <fmt/format.h>
#include <tt-logger/tt-logger.hpp>
#include <tt-metalium/program.hpp>
#include <tt_stl/assert.hpp>

#include "impl/context/metal_context.hpp"
#include "impl/program/program_impl.hpp"

namespace tt::tt_metal::flight_recorder {

namespace {

uint32_t thread_number() {
    thread_local const auto number = static_cast<uint32_t>(syscall(SYS_gettid));
    return number;
}

uint64_t env_number(const char* name, uint64_t fallback) {
    const char* value = std::getenv(name);
    return value != nullptr && *value != '\0' ? std::strtoull(value, nullptr, 10) : fallback;
}

size_t ring_bytes() { return env_number("TT_METAL_FLIGHT_RECORDER_RING_MB", 64) << 20; }

}  // namespace

Recorder* Recorder::get() {
    static Recorder* const recorder = []() -> Recorder* {
        const char* directory = std::getenv("TT_METAL_FLIGHT_RECORDER");
        if (directory == nullptr || *directory == '\0') {
            return nullptr;
        }
        auto* created = new Recorder(directory);
        std::atexit([] { get()->ring_.header().closed = 1; });
        return created;
    }();
    return recorder;
}

Recorder::Recorder(const std::filesystem::path& directory) :
    ring_(directory / fmt::format("{}.ring", getpid()), ring_bytes()),
    defs_(open(
        (directory / fmt::format("{}.defs.jsonl", getpid())).c_str(),
        O_WRONLY | O_CREAT | O_TRUNC | O_APPEND | O_CLOEXEC,
        0600)) {
    TT_FATAL(defs_ >= 0, "Cannot create the flight recorder definitions in {}", directory.string());
    auto& header = ring_.header();
    header.device_bytes_per_second = env_number("TT_METAL_FLIGHT_RECORDER_MBPS", 32) * 1'000'000;
    header.replay_period = env_number("TT_METAL_FLIGHT_RECORDER_REPLAY_PERIOD", 1);
    header.poll_us = env_number("TT_METAL_FLIGHT_RECORDER_POLL_US", 20000);
}

uint32_t Recorder::name(std::string_view name) {
    std::scoped_lock lock(mutex_);
    if (auto it = names_.find(name); it != names_.end()) {
        return it->second;
    }
    const auto number = static_cast<uint32_t>(names_.size());
    names_.emplace(name, number);
    append(fmt::format(R"({{"kind":"name","id":{},"name":"{}"}})", number, name));
    return number;
}

void Recorder::define(std::string_view line) {
    std::scoped_lock lock(mutex_);
    append(line);
}

experimental::flight_recorder::ProgramNumber Recorder::number_program(uint64_t program_id) {
    std::scoped_lock lock(mutex_);
    const bool first = programs_.insert(program_id).second;
    return {.number = program_id, .first = first};
}

// One write per line keeps the file readable after a crash.
void Recorder::append(std::string_view line) {
    std::string text(line);
    text += '\n';
    if (::write(defs_, text.data(), text.size()) != static_cast<ssize_t>(text.size()) && !defs_failed_) {
        defs_failed_ = true;
        log_warning(tt::LogMetal, "The flight recorder could not write a definition; later events may lack names");
    }
}

}  // namespace tt::tt_metal::flight_recorder

namespace tt::tt_metal::experimental::flight_recorder {

namespace impl = tt::tt_metal::flight_recorder;

bool enabled() {
    static const bool value = impl::Recorder::get() != nullptr;
    return value;
}

uint64_t now_ns() {
    timespec now{};
    clock_gettime(CLOCK_MONOTONIC, &now);
    return (static_cast<uint64_t>(now.tv_sec) * 1'000'000'000) + now.tv_nsec;
}

namespace {

void event(
    impl::EventKind kind,
    std::string_view name,
    uint64_t start_ns,
    uint64_t end_ns,
    const Args& args,
    std::string_view text) {
    impl::Recorder* recorder = impl::Recorder::get();
    if (recorder == nullptr) {
        return;
    }
    text = text.substr(0, 4096);
    impl::EventMessage message{
        .header =
            {.size = 0,
             .type = impl::MessageType::Event,
             .text_bytes = static_cast<uint16_t>(text.size()),
             .time_ns = start_ns},
        .end_ns = end_ns,
        .thread = impl::thread_number(),
        .kind = kind,
        .name = recorder->name(name)};
    std::copy(args.begin(), args.end(), message.args);
    recorder->ring().write(impl::bytes_of(message), std::as_bytes(std::span(text)));
}

}  // namespace

void span(std::string_view name, uint64_t start_ns, uint64_t end_ns, const Args& args, std::string_view text) {
    event(impl::EventKind::Span, name, start_ns, end_ns, args, text);
}

void instant(std::string_view name, const Args& args, std::string_view text) {
    const uint64_t now = now_ns();
    event(impl::EventKind::Instant, name, now, now, args, text);
}

void counter(std::string_view name, double value) {
    const uint64_t now = now_ns();
    event(impl::EventKind::Counter, name, now, now, {std::bit_cast<uint64_t>(value)}, {});
}

void define(std::string_view json_line) {
    if (impl::Recorder* recorder = impl::Recorder::get()) {
        recorder->define(json_line);
    }
}

void replay_submitted(uint64_t buffer_address) {
    if (impl::Recorder* recorder = impl::Recorder::get()) {
        instant("trace.submit", {recorder->sampler().submit(buffer_address), buffer_address});
    }
}

ProgramNumber number_program(const Program& program) {
    impl::Recorder* recorder = impl::Recorder::get();
    return recorder != nullptr ? recorder->number_program(program.impl().get_id()) : ProgramNumber{};
}

uint32_t tensix_cores(const Program& program) {
    const uint32_t index =
        MetalContext::instance().hal().get_programmable_core_type_index(HalProgrammableCoreType::TENSIX);
    return static_cast<uint32_t>(program.impl().logical_cores().at(index).size());
}

}  // namespace tt::tt_metal::experimental::flight_recorder
