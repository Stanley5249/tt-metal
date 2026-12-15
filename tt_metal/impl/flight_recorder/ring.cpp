// SPDX-FileCopyrightText: © 2026 Tenstorrent AI ULC
//
// SPDX-License-Identifier: Apache-2.0

#include "impl/flight_recorder/ring.hpp"

#include <fcntl.h>
#include <sys/mman.h>
#include <unistd.h>

#include <bit>
#include <cerrno>
#include <cstring>
#include <ctime>
#include <new>

#include <tt_stl/assert.hpp>

#include "hostdev/flight_recorder.h"

namespace tt::tt_metal::flight_recorder {

namespace {

uint64_t clock_ns(clockid_t clock) {
    timespec now{};
    clock_gettime(clock, &now);
    return (static_cast<uint64_t>(now.tv_sec) * 1'000'000'000) + now.tv_nsec;
}

}  // namespace

RingWriter::RingWriter(const std::filesystem::path& path, size_t capacity) : capacity_(std::bit_ceil(capacity)) {
    const int fd = open(path.c_str(), O_RDWR | O_CREAT | O_TRUNC | O_CLOEXEC, 0600);
    TT_FATAL(fd >= 0, "Cannot create the flight recorder ring {}: {}", path.string(), std::strerror(errno));
    const size_t size = RING_HEADER_BYTES + capacity_;
    // Allocating now turns a full filesystem into an error here instead of a SIGBUS in some later write.
    const int full = posix_fallocate(fd, 0, static_cast<off_t>(size));
    void* base = full == 0 ? mmap(nullptr, size, PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0) : MAP_FAILED;
    close(fd);
    TT_FATAL(
        base != MAP_FAILED,
        "Cannot map {} bytes for the flight recorder ring {}: {}",
        size,
        path.string(),
        std::strerror(full != 0 ? full : errno));

    header_ = new (base) RingHeader{};
    data_ = static_cast<std::byte*>(base) + RING_HEADER_BYTES;
    header_->version = RING_VERSION;
    header_->pid = static_cast<uint32_t>(getpid());
    header_->capacity = capacity_;
    header_->created_monotonic_ns = clock_ns(CLOCK_MONOTONIC);
    header_->created_realtime_ns = clock_ns(CLOCK_REALTIME);
    header_->record_version = ::flight_recorder::VERSION;
    std::atomic_thread_fence(std::memory_order_release);
    std::memcpy(header_->magic, "TTFLIGHT", sizeof(header_->magic));
}

RingWriter::~RingWriter() {
    header_->closed = 1;
    munmap(header_, RING_HEADER_BYTES + capacity_);
}

std::byte* RingWriter::reserve(size_t size) {
    const uint64_t head = header_->head.load(std::memory_order_relaxed);
    const size_t position = head % capacity_;
    const size_t segment_bytes = capacity_ / RING_SEGMENTS;
    const size_t left = capacity_ - position;
    const uint64_t start = left < size ? head + left : head;

    header_->reserved.store(start + size, std::memory_order_relaxed);
    std::atomic_thread_fence(std::memory_order_seq_cst);
    if (start != head) {
        const MessageHeader pad{.size = static_cast<uint32_t>(left), .type = MessageType::Pad};
        std::memcpy(data_ + position, &pad, std::min(sizeof(pad), left));
    }
    if (start / segment_bytes != (start + size) / segment_bytes || start == 0) {
        // The next message starts the next segment.
        const uint64_t next = start == 0 ? 0 : start + size;
        header_->segments[(next / segment_bytes) % RING_SEGMENTS].store(next, std::memory_order_relaxed);
    }
    return data_ + (start % capacity_);
}

void RingWriter::write(std::span<const std::byte> first, std::span<const std::byte> second) {
    const size_t size = (first.size() + second.size() + 7) & ~size_t{7};
    TT_FATAL(size <= capacity_ / 4, "A {}-byte message does not fit the flight recorder ring", size);
    std::scoped_lock lock(mutex_);
    std::byte* target = reserve(size);
    std::memcpy(target, first.data(), first.size());
    const auto message_bytes = static_cast<uint32_t>(size);
    std::memcpy(target + offsetof(MessageHeader, size), &message_bytes, sizeof(message_bytes));
    if (!second.empty()) {
        std::memcpy(target + first.size(), second.data(), second.size());
    }
    header_->head.store(header_->reserved.load(std::memory_order_relaxed), std::memory_order_release);
}

}  // namespace tt::tt_metal::flight_recorder
