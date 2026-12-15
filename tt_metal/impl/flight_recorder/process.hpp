// SPDX-FileCopyrightText: © 2026 Tenstorrent AI ULC
//
// SPDX-License-Identifier: Apache-2.0

#pragma once

#include <atomic>
#include <filesystem>
#include <mutex>
#include <string>
#include <string_view>
#include <unordered_map>
#include <unordered_set>

#include <tt-metalium/experimental/flight_recorder.hpp>

#include "impl/flight_recorder/sampler.hpp"
#include "impl/flight_recorder/stream.hpp"

namespace tt::tt_metal::flight_recorder {

// A small file that tools write and the drain threads read, so a tool can change the recording of a live process.
struct Settings {
    std::atomic<uint64_t> device_bytes_per_second;  // per chip; 0 pauses device reads
    std::atomic<uint32_t> replay_period;            // at least this many trace replays between sampled ones
    std::atomic<uint32_t> poll_us;
};

// The one recorder of this process. It writes to <TT_METAL_FLIGHT_RECORDER>/<pid>/.
class Recorder {
public:
    // Null when TT_METAL_FLIGHT_RECORDER is not set.
    static Recorder* get();

    ReplaySampler& sampler() { return sampler_; }
    const Settings& settings() const { return *settings_; }
    uint8_t next_opening() { return openings_++; }

    // Returns the number that stands for `text` in events.
    uint32_t string(std::string_view text);
    // Appends one JSON object to definitions.jsonl.
    void define(std::string_view line);
    experimental::flight_recorder::ProgramNumber number_program(uint64_t program_id);

private:
    struct TextHash {
        using is_transparent = void;
        size_t operator()(std::string_view s) const { return std::hash<std::string_view>{}(s); }
    };

    Recorder(const std::filesystem::path& directory, size_t buffer_bytes);

    // Needs the mutex.
    void append(std::string_view line);

    int definitions_;
    Settings* settings_;
    ReplaySampler sampler_;
    std::atomic<uint8_t> openings_ = 0;
    std::mutex mutex_;
    bool failed_ = false;
    uint32_t next_string_ = 0;
    std::unordered_map<std::string, uint32_t, TextHash, std::equal_to<>> strings_;
    std::unordered_set<uint64_t> programs_;

public:
    Stream<RecordRow> records;
    Stream<ReplayRow> replays;
    Stream<ClockRow> clocks;
    Stream<EventRow> events;
    Stream<EventRow> captures;  // the events around the capture of a trace
    Stream<TelemetryRow> telemetry;
};

}  // namespace tt::tt_metal::flight_recorder
