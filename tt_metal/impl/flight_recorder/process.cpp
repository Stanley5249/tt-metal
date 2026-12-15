// SPDX-FileCopyrightText: © 2026 Tenstorrent AI ULC
//
// SPDX-License-Identifier: Apache-2.0

#include "impl/flight_recorder/process.hpp"

#include <fcntl.h>
#include <sys/mman.h>
#include <sys/syscall.h>
#include <unistd.h>

#include <algorithm>
#include <cstdlib>
#include <ctime>
#include <limits>

#include <fmt/format.h>
#include <nlohmann/json.hpp>
#include <tt-logger/tt-logger.hpp>
#include <tt-metalium/program.hpp>
#include <tt_stl/assert.hpp>

#include "impl/context/metal_context.hpp"
#include "impl/flight_recorder/recorder.hpp"
#include "impl/program/program_impl.hpp"

namespace tt::tt_metal::flight_recorder {

namespace {

constexpr size_t SMALL_FILE = 64 << 10;
constexpr size_t LARGE_FILE = 2 << 20;
constexpr uint32_t EVENT_FILES = 4;  // for each of the two event streams
// Request ids and other texts that never repeat must not grow the process, so the table starts over at this size. A
// text that returns later gets a second number, which readers resolve like any other.
constexpr size_t REMEMBERED_STRINGS = 1 << 16;

uint32_t thread_number() {
    thread_local const auto number = static_cast<uint32_t>(syscall(SYS_gettid));
    return number;
}

uint64_t env_number(const char* name, uint64_t fallback) {
    const char* value = std::getenv(name);
    return value != nullptr && *value != '\0' ? std::strtoull(value, nullptr, 10) : fallback;
}

std::filesystem::path own_directory(const std::filesystem::path& directory) {
    auto own = directory / fmt::format("{}", getpid());
    std::filesystem::create_directories(own);
    return own;
}

int create(const std::filesystem::path& path, int flags) {
    const int file = open(path.c_str(), flags | O_CREAT | O_TRUNC | O_CLOEXEC, 0600);
    TT_FATAL(file >= 0, "Cannot create the flight recorder file {}", path.string());
    return file;
}

Settings* map_settings(const std::filesystem::path& path) {
    const int file = create(path, O_RDWR);
    const bool sized = ftruncate(file, sizeof(Settings)) == 0;
    void* base = sized ? mmap(nullptr, sizeof(Settings), PROT_READ | PROT_WRITE, MAP_SHARED, file, 0) : MAP_FAILED;
    close(file);
    TT_FATAL(base != MAP_FAILED, "Cannot map the flight recorder file {}", path.string());
    return new (base) Settings{
        .device_bytes_per_second = env_number("TT_METAL_FLIGHT_RECORDER_MBPS", 32) * 1'000'000,
        .replay_period = static_cast<uint32_t>(env_number("TT_METAL_FLIGHT_RECORDER_REPLAY_PERIOD", 1)),
        .poll_us = static_cast<uint32_t>(env_number("TT_METAL_FLIGHT_RECORDER_POLL_US", 100000))};
}

}  // namespace

Recorder* Recorder::get() {
    static Recorder* const recorder = []() -> Recorder* {
        if (level() == 0) {
            return nullptr;
        }
        auto* created = new Recorder(
            own_directory(std::getenv("TT_METAL_FLIGHT_RECORDER")),
            env_number("TT_METAL_FLIGHT_RECORDER_BUFFER_MB", 64) << 20);
        std::atexit([] {
            get()->events.close();
            get()->captures.close();
            get()->clocks.close();
        });
        return created;
    }();
    return recorder;
}

Recorder::Recorder(const std::filesystem::path& directory, size_t buffer_bytes) :
    definitions_(create(directory / "definitions.jsonl", O_WRONLY | O_APPEND)),
    settings_(map_settings(directory / "settings")),
    records(
        directory / "records",
        LARGE_FILE,
        std::max<uint32_t>(buffer_bytes / LARGE_FILE, EVENT_FILES + 2) - EVENT_FILES),
    replays(directory / "replays", SMALL_FILE, 8),
    clocks(directory / "clocks", SMALL_FILE, 8),
    events(directory / "events", LARGE_FILE, EVENT_FILES),
    captures(directory / "captures", LARGE_FILE, EVENT_FILES),
    telemetry(directory / "telemetry", SMALL_FILE, 8) {}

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

experimental::flight_recorder::ProgramNumber Recorder::number_program(uint64_t program_id) {
    std::scoped_lock lock(mutex_);
    const bool first = programs_.insert(program_id).second;
    return {.number = program_id, .first = first};
}

void Recorder::append(std::string_view line) {
    std::string text(line);
    text += '\n';
    if (::write(definitions_, text.data(), text.size()) != static_cast<ssize_t>(text.size()) && !failed_) {
        failed_ = true;
        log_warning(tt::LogMetal, "The flight recorder could not write a definition; later events may lack names");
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
    impl::EventRow row{
        .start_ns = start_ns,
        .end_ns = end_ns,
        .thread = impl::thread_number(),
        .kind = static_cast<uint32_t>(kind),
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

}  // namespace

void span(std::string_view name, uint64_t start_ns, uint64_t end_ns, const Args& args, std::string_view text) {
    event(impl::EventKind::Span, name, start_ns, end_ns, args, text);
}

void instant(std::string_view name, const Args& args, std::string_view text) {
    const uint64_t now = now_ns();
    event(impl::EventKind::Instant, name, now, now, args, text);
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
