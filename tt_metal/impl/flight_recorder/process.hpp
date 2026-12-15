// SPDX-FileCopyrightText: © 2026 Tenstorrent AI ULC
//
// SPDX-License-Identifier: Apache-2.0

#pragma once

#include <filesystem>
#include <mutex>
#include <string>
#include <string_view>
#include <unordered_map>
#include <unordered_set>

#include <tt-metalium/experimental/flight_recorder.hpp>

#include "impl/flight_recorder/ring.hpp"
#include "impl/flight_recorder/sampler.hpp"

namespace tt::tt_metal::flight_recorder {

// What a process records into. One per process, and never destroyed: static destructors and detached threads may
// still record.
class Recorder {
public:
    // Null when TT_METAL_FLIGHT_RECORDER is not set.
    static Recorder* get();

    RingWriter& ring() { return ring_; }
    ReplaySampler& sampler() { return sampler_; }

    // Returns the number that stands for `name` in events.
    uint32_t name(std::string_view name);
    void define(std::string_view line);
    experimental::flight_recorder::ProgramNumber number_program(uint64_t program_id);

private:
    struct NameHash {
        using is_transparent = void;
        size_t operator()(std::string_view s) const { return std::hash<std::string_view>{}(s); }
    };

    explicit Recorder(const std::filesystem::path& directory);

    // Needs the mutex.
    void append(std::string_view line);

    RingWriter ring_;
    ReplaySampler sampler_;
    std::mutex mutex_;
    int defs_;
    bool defs_failed_ = false;
    std::unordered_map<std::string, uint32_t, NameHash, std::equal_to<>> names_;
    std::unordered_set<uint64_t> programs_;
};

}  // namespace tt::tt_metal::flight_recorder
