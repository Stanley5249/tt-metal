// SPDX-FileCopyrightText: © 2026 Tenstorrent AI ULC
//
// SPDX-License-Identifier: Apache-2.0

#pragma once

// The files a recorded process writes. Each kind of row has its own stream, and a stream is a series of fixed-size
// files that the process maps and fills:
//
//   <directory>/<pid>/<stream>.<number>   StreamHeader, schema, then rows from STREAM_DATA_OFFSET
//
// A file is never rewritten, so a reader can copy rows at any time, also after the process died. A reader deletes the
// files it has finished. When more than `kept_files` exist, the writer deletes the oldest one, and the gap in the row
// numbers shows how much was lost. The schema is a numpy dtype, so a reader needs no knowledge of the structs below.

#include <atomic>
#include <cstddef>
#include <cstdint>
#include <filesystem>
#include <mutex>
#include <span>
#include <string>

#include "hostdev/flight_recorder.h"

namespace tt::tt_metal::flight_recorder {

constexpr size_t STREAM_DATA_OFFSET = 4096;

struct StreamHeader {
    char magic[8];  // "TTSTREAM"
    uint32_t row_bytes;
    uint32_t schema_bytes;        // the schema follows this header
    uint64_t first;               // number of the file's first row in the whole stream
    uint64_t capacity;            // rows that fit
    std::atomic<uint64_t> count;  // rows written
    std::atomic<uint64_t> done;   // 1 when the writer will not add rows
};
static_assert(std::atomic<uint64_t>::is_always_lock_free);

// One op on one core, as the core wrote it. The host adds where it came from.
struct RecordRow {
    uint64_t index;   // number of the record in this core's lifetime
    uint32_t replay;  // trace replays this core had seen; the full number behind record.trace_replay
    uint8_t opening;  // which opening of the chip in this process
    uint8_t chip;
    uint8_t x;  // logical core
    uint8_t y;
    ::flight_recorder::OpRecord record;
};
static_assert(sizeof(RecordRow) == 80);

// One trace replay on one chip, read or not. Times are the cores' cycles, the earliest begin and the latest end.
struct ReplayRow {
    uint64_t begin;  // the replay reached the first core
    uint64_t end;    // the last op before the next replay ended on the last core
    uint64_t trace;  // address of the trace's buffer, as in the trace.submit event
    uint32_t replay;
    uint32_t records;  // what the cores wrote for it
    uint8_t opening;
    uint8_t chip;
    uint8_t read;    // a ReadReason
    uint8_t pad[5];  // makes the size a multiple of 8
};

enum class ReadReason : uint8_t {
    Skipped = 0,
    Sampled = 1,  // chosen at random before it ran, the same replays on every chip
    First = 2,    // among the first replays of its trace
    Slow = 3,     // took longer than its trace usually does on this chip
    Idle = 4,     // the chip sent no other replay for a while, so there was time to read it
    Lost = 5,     // chosen, but overwritten on the device before the host came
};

struct ClockRow {
    uint64_t before_ns;  // host clock around the register read
    uint64_t after_ns;
    uint64_t cycles;
    uint32_t opening;
    uint32_t chip;
};

enum class EventKind : uint32_t { Span = 0, Instant = 1 };

struct EventRow {
    uint64_t start_ns;
    uint64_t end_ns;
    uint64_t args[4];
    uint32_t thread;
    uint32_t kind;
    uint32_t name;  // numbers of {"kind": "string"} lines in the definitions
    uint32_t text;
};

// What one drain thread did so far.
struct TelemetryRow {
    uint64_t time_ns;
    uint32_t opening;
    uint32_t chip;
    uint64_t cores;
    uint64_t polls;
    uint64_t composed;       // records the cores wrote
    uint64_t read;           // records copied to the stream
    uint64_t skipped;        // left behind to stay inside the budget
    uint64_t lost;           // overwritten on the device before the host came
    uint64_t invalid;        // failed the sequence or check test
    uint64_t read_ns;        // host time spent in device reads
    uint64_t busy_cycles;    // core time spent recording, summed over cores
    uint64_t forced_pushes;  // batches that a busy core sent between two ops
};

// Returns the numpy dtype of a row as JSON.
template <typename Row>
std::string schema_of();

class StreamWriter {
public:
    // Creates files that hold `file_bytes` each. Keeps the newest `kept_files`.
    StreamWriter(
        std::filesystem::path path, size_t row_bytes, std::string schema, size_t file_bytes, uint32_t kept_files);
    ~StreamWriter();
    StreamWriter(const StreamWriter&) = delete;
    StreamWriter& operator=(const StreamWriter&) = delete;

    void append(std::span<const std::byte> rows);
    // Tells readers that no more rows follow. The process may end at any time after this.
    void close();

private:
    // These need the mutex. Opening returns what went wrong, or nothing.
    std::string open_file();
    void close_file();

    std::mutex mutex_;
    std::filesystem::path path_;
    size_t row_bytes_;
    std::string schema_;
    size_t file_bytes_;
    uint32_t kept_files_;
    uint32_t number_ = 0;
    uint64_t written_ = 0;
    StreamHeader* header_ = nullptr;
};

template <typename Row>
class Stream {
public:
    Stream(const std::filesystem::path& path, size_t file_bytes, uint32_t kept_files) :
        writer_(path, sizeof(Row), schema_of<Row>(), file_bytes, kept_files) {}
    void append(std::span<const Row> rows) { writer_.append(std::as_bytes(rows)); }
    void append(const Row& row) { append(std::span(&row, 1)); }
    void close() { writer_.close(); }

private:
    StreamWriter writer_;
};

}  // namespace tt::tt_metal::flight_recorder
