// SPDX-FileCopyrightText: © 2026 Tenstorrent AI ULC
//
// SPDX-License-Identifier: Apache-2.0

#pragma once

#include <atomic>
#include <cstddef>
#include <cstdint>
#include <filesystem>
#include <mutex>
#include <span>

// The flight recorder's file format: a 4096-byte header, then `capacity` bytes of messages that wrap around.
//
// Offsets count bytes since the ring was created and never wrap; offset % capacity is the position in the file.
// A writer raises `reserved` before it overwrites old bytes and `head` after the new bytes are complete, so a
// reader that copies [from, to) owns a clean copy when to <= head held before and reserved - capacity <= from
// holds after. Every message is 8-byte aligned and contiguous; a Pad message fills the end of the file.

namespace tt::tt_metal::flight_recorder {

constexpr uint32_t RING_VERSION = 1;
constexpr size_t RING_HEADER_BYTES = 4096;
constexpr size_t RING_SEGMENTS = 64;

enum class MessageType : uint16_t {
    Pad = 0,
    Records = 1,    // RecordsMessage, then count OpRecords
    Clock = 2,      // ClockMessage
    Event = 3,      // EventMessage, then text
    Telemetry = 4,  // TelemetryMessage
};

struct MessageHeader {
    uint32_t size;  // whole message, a multiple of 8
    MessageType type;
    uint16_t text_bytes;  // Event only
    uint64_t time_ns;
};
static_assert(sizeof(MessageHeader) == 16);

struct RecordsMessage {
    MessageHeader header;
    uint32_t chip;
    uint16_t x;  // logical core
    uint16_t y;
    uint64_t first;  // index of the first record in this core's lifetime
    uint32_t count;
    uint32_t boundary;  // bit 0: `first` starts a trace replay; bit 1: the last record ends one
};
static_assert(sizeof(RecordsMessage) == 40);

// The chip's Tensix wall clock read `cycles` at some moment in [before_ns, after_ns].
struct ClockMessage {
    MessageHeader header;
    uint32_t chip;
    uint32_t source;  // 0: register read, 1: firmware ping
    uint64_t before_ns;
    uint64_t after_ns;
    uint64_t cycles;
};
static_assert(sizeof(ClockMessage) == 48);

enum class EventKind : uint32_t { Span = 0, Instant = 1, Counter = 2 };

struct EventMessage {
    MessageHeader header;  // time_ns is the start
    uint64_t end_ns;
    uint32_t thread;
    EventKind kind;
    uint32_t name;  // a {"kind": "name"} line of the definitions file
    uint32_t reserved;
    uint64_t args[4];  // args[0] holds a Counter's double
};
static_assert(sizeof(EventMessage) == 72);

// Totals since the chip opened.
struct TelemetryMessage {
    MessageHeader header;
    uint32_t chip;
    uint32_t cores;
    uint64_t polls;
    uint64_t composed;  // records the device wrote
    uint64_t read;      // records copied to this ring
    uint64_t skipped;   // left behind to stay inside the budget
    uint64_t lost;      // overwritten on the device before the host came
    uint64_t invalid;   // failed the sequence or check test
    uint64_t bytes;
    uint64_t read_ns;      // host time spent in device reads
    uint64_t busy_cycles;  // device time spent recording, summed over cores
    uint64_t forced_pushes;
};
static_assert(sizeof(TelemetryMessage) == 104);

struct RingHeader {
    char magic[8];  // "TTFLIGHT"
    uint32_t version;
    uint32_t pid;
    uint64_t capacity;
    uint64_t created_monotonic_ns;
    uint64_t created_realtime_ns;
    uint32_t record_version;
    uint32_t closed;

    alignas(64) std::atomic<uint64_t> head;
    std::atomic<uint64_t> reserved;
    // First message at or after each 1/64 of the capacity, so a late reader can find a message boundary.
    alignas(64) std::atomic<uint64_t> segments[RING_SEGMENTS];

    // Written by readers and read by the drain threads, so a tool can change the recording of a live process.
    alignas(64) std::atomic<uint64_t> device_bytes_per_second;  // per chip; 0 pauses device reads
    std::atomic<uint32_t> replay_period;                        // at least this many trace replays between sampled ones
    std::atomic<uint32_t> poll_us;
};
static_assert(sizeof(RingHeader) <= RING_HEADER_BYTES);
static_assert(std::atomic<uint64_t>::is_always_lock_free);

template <typename T>
std::span<const std::byte> bytes_of(const T& value) {
    return std::as_bytes(std::span(&value, 1));
}

class RingWriter {
public:
    RingWriter(const std::filesystem::path& path, size_t capacity);
    ~RingWriter();
    RingWriter(const RingWriter&) = delete;
    RingWriter& operator=(const RingWriter&) = delete;

    // Appends one message. `first` starts with a MessageHeader whose size this fills in.
    void write(std::span<const std::byte> first, std::span<const std::byte> second = {});

    RingHeader& header() { return *header_; }

private:
    std::byte* reserve(size_t size);

    std::mutex mutex_;
    RingHeader* header_ = nullptr;
    std::byte* data_ = nullptr;
    size_t capacity_ = 0;
};

}  // namespace tt::tt_metal::flight_recorder
