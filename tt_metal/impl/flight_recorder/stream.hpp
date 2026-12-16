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
#include "hostdev/flight_sampler.h"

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

// One op on one core, as the core wrote it. The host adds where it came from.
#define FLIGHT_RECORDER_RECORD_COLUMNS                                                                          \
    "index:4 stretch:4 replay:4 opening:1 chip:1 x:1 y:1 sequence:2 check:2 program:4 replay_low:2 start_hi:2 " \
    "start_lo:4 cycles:2 flags:2 fpu:2 sfpu:2 unpacker:2 packer:2 noc_read:2 noc_write:2"
struct RecordRow {
    uint32_t index;    // number of the record in this core's lifetime
    uint32_t stretch;  // rises when the host skipped records, so equal numbers mean an unbroken run
    uint32_t replay;   // the full number behind record.replay
    uint8_t opening;   // which opening of the chip in this process
    uint8_t chip;
    uint8_t x;  // logical core
    uint8_t y;
    ::flight_recorder::OpRecord record;
    static constexpr std::string_view COLUMNS = FLIGHT_RECORDER_RECORD_COLUMNS;
};
struct WaitsRow : RecordRow {
    ::flight_recorder::OpWaits waits;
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

// One tick of a register sampler. The {"kind": "probe"} lines of the definitions say what each value is.
struct SampledRow {
    uint32_t opening;
    uint32_t chip;
    uint32_t stretch;
    uint32_t sampler;
    uint32_t index;  // number of the tick in the sampler's lifetime
    uint32_t page;
    uint32_t words[::flight_recorder::SAMPLE_WORDS];
    static constexpr std::string_view COLUMNS =
        "opening:4 chip:4 stretch:4 sampler:4 index:4 page:4 begin_lo:4 begin_hi:4 worker_lo:4 worker_hi:4 "
        "worker_cycles:4 cycles:4 value:64*4";
};

// Why the host read a part of a chip's records and samples.
enum class ReadReason : uint32_t {
    SHARE = 1,  // its time slot was chosen at random
    SLOW = 2,   // a replay took longer than others of its kind
    TAIL = 3,   // the newest records of a chip that stopped
};

// One part of a chip's time that the host chose to read, and what it got. Time that no row covers was left out on
// purpose. Loss has counts of its own.
struct ReadRow {
    uint64_t begin;  // in the workers' cycles
    uint64_t end;
    uint32_t stretch;
    uint32_t reason;
    uint32_t replay;        // the slow one, or 0
    uint32_t records;       // op records that arrived
    uint32_t records_lost;  // chosen, but overwritten first or damaged
    uint32_t records_left;  // of a slow replay, but more than the byte budget allowed
    uint32_t blocks;        // the same for blocks of samples
    uint32_t blocks_lost;
    uint32_t blocks_left;
    uint32_t opening;
    uint32_t chip;
    uint32_t reserved;
    static constexpr std::string_view COLUMNS =
        "begin:8 end:8 stretch:4 reason:4 replay:4 records:4 records_lost:4 records_left:4 blocks:4 blocks_lost:4 "
        "blocks_left:4 opening:4 chip:4 reserved:4";
};

// What one chip and its reader did so far, and the chip's condition.
struct TelemetryRow {
    uint64_t time_ns;
    uint64_t composed;      // records the cores wrote
    uint64_t read;          // records copied to the stream
    uint64_t overwritten;   // chosen, but gone from the device before the host came
    uint64_t invalid;       // failed the sequence or check test
    uint64_t read_ns;       // host time spent in device reads
    uint64_t busy_cycles;   // core time spent recording, summed over cores
    uint64_t samples_read;  // rows
    uint64_t blocks_read;   // of samples
    uint64_t blocks_lost;   // chosen, but overwritten first or damaged
    uint32_t aiclk_mhz;     // the rest is the latest report of the chip's firmware, or 0
    uint32_t power_w;
    uint32_t current_a;
    uint32_t core_mv;
    uint32_t asic_mc;    // temperature in thousandths of a degree
    uint32_t throttler;  // Wormhole's THROTTLER word
    uint32_t opening;
    uint32_t chip;
    static constexpr std::string_view COLUMNS =
        "time_ns:8 composed:8 read:8 overwritten:8 invalid:8 read_ns:8 busy_cycles:8 samples_read:8 "
        "blocks_read:8 blocks_lost:8 aiclk_mhz:4 power_w:4 current_a:4 core_mv:4 asic_mc:4 throttler:4 opening:4 "
        "chip:4";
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
