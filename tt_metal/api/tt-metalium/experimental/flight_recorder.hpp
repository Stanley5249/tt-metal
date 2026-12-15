// SPDX-FileCopyrightText: © 2026 Tenstorrent AI ULC
//
// SPDX-License-Identifier: Apache-2.0

#pragma once

#include <array>
#include <cstdint>
#include <optional>
#include <string_view>

// The flight recorder keeps one bounded timeline of host and device work while a program runs.
//
// TT_METAL_FLIGHT_RECORDER=<directory> turns it on. Each process then owns the folder <directory>/<pid>:
//   <stream>.<number>   rows of one kind, such as op records or host events (impl/flight_recorder/stream.hpp)
//   definitions.jsonl   one JSON line per text, op, and chip that the rows refer to by number
//   settings            what a tool may change while the process runs (impl/flight_recorder/process.hpp)
// A reader may follow the files live or open them after the process died. Writers never wait for a reader.
//
// Times are CLOCK_MONOTONIC nanoseconds, which other processes on the host can produce too.

namespace tt::tt_metal {
class Program;
}

namespace tt::tt_metal::experimental::flight_recorder {

// Meaning of each argument belongs to the event's name.
using Args = std::array<uint64_t, 4>;

bool enabled();

uint64_t now_ns();

// `text` is written once and then referred to by number, so use texts that repeat where possible.
void span(std::string_view name, uint64_t start_ns, uint64_t end_ns, const Args& args = {}, std::string_view text = {});
void instant(std::string_view name, const Args& args = {}, std::string_view text = {});

// Appends a JSON object to the definitions file. The caller serializes it.
void define(std::string_view json_line);

// Returns a program's number, and whether this is the first time the recorder sees it, so that the caller
// describes it once with define().
struct ProgramNumber {
    uint64_t number = 0;
    bool first = false;
};
ProgramNumber number_program(const Program& program);

// How many Tensix cores record the program, so that a reader notices an op whose records are partly missing.
uint32_t tensix_cores(const Program& program);

// Records that the next trace or command list replay was sent, as "trace.submit" with the number that every core
// gives the replay's records. Numbers restart when devices open.
void replay_submitted(uint64_t buffer_address);

// Records a span from construction to destruction.
class Scope {
public:
    explicit Scope(std::string_view name, const Args& args = {}) : name_(name), args_(args) {
        if (enabled()) {
            start_ns_ = now_ns();
        }
    }
    ~Scope() {
        if (start_ns_ != 0) {
            span(name_, start_ns_, now_ns(), args_);
        }
    }
    Scope(const Scope&) = delete;
    Scope& operator=(const Scope&) = delete;

private:
    std::string_view name_;
    Args args_;
    uint64_t start_ns_ = 0;
};

}  // namespace tt::tt_metal::experimental::flight_recorder
