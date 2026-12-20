// SPDX-FileCopyrightText: © 2026 Tenstorrent AI ULC
//
// SPDX-License-Identifier: Apache-2.0

#pragma once

// The files a recorded process writes. Each kind of row has its own stream, and a stream is a series of fixed-size
// files that the process maps and fills:
//
//   <directory>/<pid>/<stream>.<number>   StreamHeader, columns, then rows from STREAM_DATA_OFFSET
//
// Rows never change once written, so a reader can copy them at any time, also after the process died. A reader takes a
// file when the writer is done with it, and deletes it. When more than `kept_files` exist, the writer deletes the
// oldest one, and the gap in the row numbers shows how much was lost.

#include <atomic>
#include <cstddef>
#include <cstdint>
#include <filesystem>
#include <mutex>
#include <span>
#include <string_view>

#include "hostdev/flight_recorder.h"

namespace tt::tt_metal::flight_recorder {

constexpr size_t STREAM_DATA_OFFSET = 4096;

struct StreamHeader {
    char magic[8];  // "TTSTREAM"
    uint64_t row_bytes;
    uint64_t first;               // number of the file's first row in the whole stream
    std::atomic<uint64_t> count;  // rows written
    std::atomic<uint64_t> done;   // 1 when the writer will not add rows
};
static_assert(std::atomic<uint64_t>::is_always_lock_free);

// Each row names its columns as "name:bytes" or "name:count*bytes", all unsigned, in the order of its fields. They go
// into the file, so a reader has no copy of these structs. It must check that they add up to row_bytes.

// One op on one core: where the record came from, and then the record without the fields that follow from the rest. The
// reader has checked `sequence`, the low half of `index`, and `check`, the XOR of the record's other half-words. The
// record's own `replay` and `start_hi` are the low halves of the full ones. A checksum hardly compresses, so leaving
// these out makes compressed files about 20% smaller.
#define FLIGHT_RECORDER_RECORD_COLUMNS                                                              \
    "index:4 stretch:4 replay:4 opening:1 chip:1 x:1 y:1 program:4 start_hi:4 start_lo:4 cycles:2 " \
    "flags:2 fpu:2 sfpu:2 unpacker:2 packer:2 noc_read:2 noc_write:2"
struct RecordOrigin {
    uint32_t index;    // number of the record in this core's lifetime
    uint32_t stretch;  // rises when the host skipped records, so equal numbers mean an unbroken run
    uint32_t replay;   // the full number behind the record's
    uint8_t opening;   // which opening of the chip in this process
    uint8_t chip;
    uint8_t x;  // logical core
    uint8_t y;
};
static_assert(sizeof(RecordOrigin) == 16);
// The part of a record from start_lo on, with the waits of level 2, stays in one piece.
constexpr size_t RECORD_TAIL = offsetof(::flight_recorder::OpRecord, start_lo);
constexpr size_t RECORD_ROW_EXTRA =
    sizeof(RecordOrigin) + sizeof(::flight_recorder::OpRecord::program) + sizeof(uint32_t) - RECORD_TAIL;
struct RecordRow {
    std::byte bytes[RECORD_ROW_EXTRA + sizeof(::flight_recorder::OpRecord)];
    static constexpr std::string_view COLUMNS = FLIGHT_RECORDER_RECORD_COLUMNS;
};
struct WaitsRow {
    std::byte bytes[sizeof(RecordRow) + sizeof(::flight_recorder::OpWaits)];
    static constexpr std::string_view COLUMNS = FLIGHT_RECORDER_RECORD_COLUMNS " brisc:3*2 ncrisc:3*2 mark:10*2";
};

// One trace replay on one chip, from what every core noted when it and the next replay arrived. Times are the cores'
// cycles, the earliest begin and the latest end.
struct ReplayRow {
    uint64_t begin;  // the replay reached the first core
    uint64_t end;    // the last op before the next replay ended on the last core
    uint32_t replay;
    uint32_t records;  // what the cores wrote for it
    uint32_t opening;
    uint32_t chip;
    static constexpr std::string_view COLUMNS = "begin:8 end:8 replay:4 records:4 opening:4 chip:4";
};

struct ClockRow {
    uint64_t before_ns;  // host clock around the register read
    uint64_t after_ns;
    uint64_t cycles;
    uint32_t opening;
    uint32_t chip;
    static constexpr std::string_view COLUMNS = "before_ns:8 after_ns:8 cycles:8 opening:4 chip:4";
};

struct EventRow {
    uint64_t start_ns;
    uint64_t end_ns;  // equal to start_ns for a moment
    uint64_t args[4];
    uint32_t thread;
    uint32_t name;  // numbers of {"kind": "string"} lines in the definitions
    uint32_t text;
    uint32_t reserved;
    static constexpr std::string_view COLUMNS = "start_ns:8 end_ns:8 args:4*8 thread:4 name:4 text:4 reserved:4";
};

// What one chip and its reader did so far.
struct TelemetryRow {
    uint64_t time_ns;
    uint64_t composed;      // records the cores wrote
    uint64_t read;          // records copied to the stream
    uint64_t overwritten;   // gone from the device before the host came, or skipped to keep up
    uint64_t invalid;       // failed the sequence or check test
    uint64_t read_ns;       // host time spent in device reads
    uint64_t busy_cycles;   // core time spent recording, summed over cores
    uint32_t opening;
    uint32_t chip;
    static constexpr std::string_view COLUMNS =
        "time_ns:8 composed:8 read:8 overwritten:8 invalid:8 read_ns:8 busy_cycles:8 opening:4 "
        "chip:4";
};

// Words of a block of device registers, exactly as one host read returned them. The {"kind": "source"} line of the
// definitions says which registers these are. A block of more than eight words takes several rows with the same times.
struct ReadingRow {
    uint64_t before_ns;  // host clock around the read
    uint64_t after_ns;
    uint32_t source;
    uint32_t first;  // place in the block of the row's first word
    uint32_t opening;
    uint32_t chip;
    uint32_t words[8];  // zeros after the end of the block
    static constexpr std::string_view COLUMNS = "before_ns:8 after_ns:8 source:4 first:4 opening:4 chip:4 word:8*4";
};

class StreamWriter {
public:
    // Creates files that hold `file_bytes` each. Keeps the newest `kept_files`.
    StreamWriter(
        std::filesystem::path path, size_t row_bytes, std::string_view columns, size_t file_bytes, uint32_t kept_files);
    StreamWriter(const StreamWriter&) = delete;
    StreamWriter& operator=(const StreamWriter&) = delete;

    void append(std::span<const std::byte> rows);
    // Ends a file that has rows and is old enough, so that a reader sees them. The age grows with the stream's, so a
    // long run does not leave thousands of files.
    void turn_page(uint64_t now_ns);
    // Tells readers that no more rows follow. The process may end at any time after this.
    void close();

private:
    // These need the mutex.
    void open_file();
    void close_file();

    std::mutex mutex_;
    std::filesystem::path path_;
    size_t row_bytes_;
    std::string_view columns_;
    size_t file_bytes_;
    uint32_t kept_files_;
    uint32_t number_ = 0;
    uint64_t written_ = 0;
    uint64_t started_ns_ = 0;
    uint64_t opened_ns_ = 0;
    StreamHeader* header_ = nullptr;
};

template <typename Row>
class Stream : public StreamWriter {
public:
    Stream(const std::filesystem::path& path, size_t file_bytes, uint32_t kept_files) :
        StreamWriter(path, sizeof(Row), Row::COLUMNS, file_bytes, kept_files) {}
    void append(std::span<const Row> rows) { StreamWriter::append(std::as_bytes(rows)); }
    void append(const Row& row) { append(std::span(&row, 1)); }
};

}  // namespace tt::tt_metal::flight_recorder
