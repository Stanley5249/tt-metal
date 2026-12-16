// SPDX-FileCopyrightText: © 2026 Tenstorrent AI ULC
//
// SPDX-License-Identifier: Apache-2.0

#pragma once

// What the rest of tt-metal calls, and the process-wide state behind it. Events go through
// tt-metalium/experimental/flight_recorder.hpp.

#include <array>
#include <atomic>
#include <cstdint>
#include <cstdlib>
#include <filesystem>
#include <mutex>
#include <string>
#include <string_view>
#include <unordered_map>
#include <unordered_set>
#include <vector>

#include <tt-metalium/buffer_types.hpp>

#include "impl/flight_recorder/stream.hpp"

namespace tt::tt_metal {
class AllocatorImpl;
class Device;
class IDevice;
class MetalEnvImpl;
struct TraceNode;

namespace flight_recorder {

// 0: off, 1: op times and engine counters, 2: also what the data movement kernels waited for, 3: also the marks that
// kernels set.
inline uint32_t level() {
    static const uint32_t value = [] {
        const char* directory = std::getenv("TT_METAL_FLIGHT_RECORDER");
        const char* level = std::getenv("TT_METAL_FLIGHT_RECORDER_LEVEL");
        if (directory == nullptr || *directory == '\0') {
            return 0u;
        }
        return level != nullptr && (*level == '2' || *level == '3') ? static_cast<uint32_t>(*level - '0') : 1u;
    }();
    return value;
}

// Starts and stops one reader thread per chip. They do nothing when the recorder is off.
void start_devices(MetalEnvImpl& env, const std::vector<Device*>& devices);
void stop_devices();

void buffer_event(
    std::string_view event, BufferType type, uint64_t address, uint64_t size, const AllocatorImpl* allocator);

// Writes the kernel bytes that the dispatcher sends before each launch of a trace, and where it puts each kernel's code
// when program counters are sampled.
void trace_recorded(IDevice& device, const std::vector<TraceNode*>& nodes);

// Which parts of the run the host reads.
//
// TT_METAL_FLIGHT_RECORDER_READ chooses time slots at random, whatever runs in them:
//
//   auto   as many as the link and the byte budget allow (default)
//   all    all of them
//   1/8    one of eight; any power of two
//   none   none
//
// TT_METAL_FLIGHT_RECORDER_SLOW also reads each trace replay that took more than so many times as long as the latest
// others of its trace, such as 1.25. A replay lasts until the next one begins to run, so work between two replays
// makes the first one slow. The chip's rings still hold it when the host finds out. 0 turns this off (default).
struct ReadPolicy {
    static constexpr uint32_t NEVER = 64;
    bool automatic = true;
    uint32_t level = 0;  // one slot in 2^level is read, unless automatic
    double slow = 0;

    static ReadPolicy from_environment();
};

// The one recorder of this process. It writes to <TT_METAL_FLIGHT_RECORDER>/<pid>/.
class Recorder {
public:
    // Null when the recorder is off.
    static Recorder* get();

    // Returns the number that stands for `text` in events.
    uint32_t string(std::string_view text);
    // Appends one JSON object to definitions.jsonl.
    void define(std::string_view line);
    // Whether this is the first call for a program.
    bool is_new(uint64_t program);

    // Bytes that each chip may be read per second, and after how many bytes that rate halves (0: never), so that a
    // run of any length fits on a disk.
    const uint64_t bytes_per_second;
    const uint64_t halving_bytes;
    const ReadPolicy policy;
    uint8_t openings = 0;
    std::atomic<uint64_t> replays_submitted = 0;
    std::array<std::atomic<uint64_t>, 4096> replay_buffers{};  // what the latest replays sent, by their number

private:
    struct TextHash {
        using is_transparent = void;
        size_t operator()(std::string_view s) const { return std::hash<std::string_view>{}(s); }
    };

    Recorder(const std::filesystem::path& directory, size_t buffer_bytes);
    void append(std::string_view line);  // needs the mutex

    int definitions_;
    std::mutex mutex_;
    uint32_t next_string_ = 0;
    std::unordered_map<std::string, uint32_t, TextHash, std::equal_to<>> strings_;
    std::unordered_set<uint64_t> programs_;

public:
    StreamWriter records;  // of RecordRow or WaitsRow
    Stream<ReplayRow> replays;
    Stream<ClockRow> clocks;
    Stream<EventRow> events;
    Stream<EventRow> captures;  // the events around the capture of a trace
    Stream<TelemetryRow> telemetry;
    Stream<SampledRow> samples;
    Stream<ReadRow> reads;
    const std::array<StreamWriter*, 8> streams{
        &records, &replays, &clocks, &events, &captures, &telemetry, &samples, &reads};
};

}  // namespace flight_recorder
}  // namespace tt::tt_metal
