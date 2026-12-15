// SPDX-FileCopyrightText: © 2026 Tenstorrent AI ULC
//
// SPDX-License-Identifier: Apache-2.0

#include "impl/flight_recorder/stream.hpp"

#include <fcntl.h>
#include <sys/mman.h>
#include <unistd.h>

#include <algorithm>
#include <cerrno>
#include <cstring>
#include <new>
#include <type_traits>

#include <fmt/format.h>
#include <fmt/ranges.h>
#include <tt-logger/tt-logger.hpp>
#include <tt_stl/assert.hpp>

namespace tt::tt_metal::flight_recorder {

namespace {

template <typename T>
std::string field(const char* name, size_t offset) {
    using Element = std::remove_all_extents_t<T>;
    static_assert(std::is_unsigned_v<Element>);
    const std::string count = std::is_array_v<T> ? fmt::format("{}", sizeof(T) / sizeof(Element)) : "";
    return fmt::format(R"(["{}","{}<u{}",{}])", name, count, sizeof(Element), offset);
}

std::string schema(std::initializer_list<std::string> fields) { return fmt::format("[{}]", fmt::join(fields, ",")); }

}  // namespace

// NOLINTNEXTLINE(cppcoreguidelines-macro-usage): a field's name has no other spelling
#define FIELD(name) field<decltype(Row::name)>(#name, offsetof(Row, name))

template <>
std::string schema_of<RecordRow>() {
    using Row = RecordRow;
    using Op = ::flight_recorder::OpRecord;
// NOLINTNEXTLINE(cppcoreguidelines-macro-usage)
#define OP_FIELD(name) field<decltype(Op::name)>(#name, offsetof(Row, record) + offsetof(Op, name))
    return schema(
        {FIELD(index),
         FIELD(replay),
         FIELD(opening),
         FIELD(chip),
         FIELD(x),
         FIELD(y),
         OP_FIELD(program_id),
         OP_FIELD(start_hi),
         OP_FIELD(start_lo),
         OP_FIELD(total),
         OP_FIELD(flags),
         OP_FIELD(risc_start),
         OP_FIELD(risc_duration),
         OP_FIELD(fpu_busy),
         OP_FIELD(sfpu_busy),
         OP_FIELD(unpack_busy),
         OP_FIELD(pack_busy),
         OP_FIELD(wait),
         OP_FIELD(noc_read_words),
         OP_FIELD(noc_write_words),
         OP_FIELD(launch)});
#undef OP_FIELD
}

template <>
std::string schema_of<ReplayRow>() {
    using Row = ReplayRow;
    return schema(
        {FIELD(begin),
         FIELD(end),
         FIELD(trace),
         FIELD(replay),
         FIELD(records),
         FIELD(opening),
         FIELD(chip),
         FIELD(read)});
}

template <>
std::string schema_of<ClockRow>() {
    using Row = ClockRow;
    return schema({FIELD(before_ns), FIELD(after_ns), FIELD(cycles), FIELD(opening), FIELD(chip)});
}

template <>
std::string schema_of<EventRow>() {
    using Row = EventRow;
    return schema({FIELD(start_ns), FIELD(end_ns), FIELD(args), FIELD(thread), FIELD(kind), FIELD(name), FIELD(text)});
}

template <>
std::string schema_of<TelemetryRow>() {
    using Row = TelemetryRow;
    return schema(
        {FIELD(time_ns),
         FIELD(opening),
         FIELD(chip),
         FIELD(cores),
         FIELD(polls),
         FIELD(composed),
         FIELD(read),
         FIELD(skipped),
         FIELD(lost),
         FIELD(invalid),
         FIELD(read_ns),
         FIELD(busy_cycles),
         FIELD(forced_pushes)});
}
#undef FIELD

StreamWriter::StreamWriter(
    std::filesystem::path path, size_t row_bytes, std::string schema, size_t file_bytes, uint32_t kept_files) :
    path_(std::move(path)),
    row_bytes_(row_bytes),
    schema_(std::move(schema)),
    file_bytes_(file_bytes),
    kept_files_(kept_files) {
    TT_FATAL(
        sizeof(StreamHeader) + schema_.size() <= STREAM_DATA_OFFSET && file_bytes_ >= STREAM_DATA_OFFSET + row_bytes_,
        "The flight recorder stream {} has a bad layout",
        path_.string());
    const std::string problem = open_file();
    TT_FATAL(problem.empty(), "{}", problem);
}

StreamWriter::~StreamWriter() { close(); }

std::string StreamWriter::open_file() {
    const std::string target = fmt::format("{}.{:06}", path_.string(), number_);
    // A reader sees the file only once its header is complete.
    const std::string hidden = path_.parent_path() / fmt::format(".{}", path_.filename().string());
    const int fd = open(hidden.c_str(), O_RDWR | O_CREAT | O_TRUNC | O_CLOEXEC, 0600);
    if (fd < 0) {
        return fmt::format("Cannot create the flight recorder file {}: {}", hidden, std::strerror(errno));
    }
    // Allocating now turns a full filesystem into an error here instead of a SIGBUS in some later write.
    const int full = posix_fallocate(fd, 0, static_cast<off_t>(file_bytes_));
    void* base = full == 0 ? mmap(nullptr, file_bytes_, PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0) : MAP_FAILED;
    ::close(fd);
    if (base == MAP_FAILED) {
        return fmt::format(
            "Cannot map {} bytes for the flight recorder file {}: {}",
            file_bytes_,
            hidden,
            std::strerror(full != 0 ? full : errno));
    }
    header_ = new (base) StreamHeader{
        .magic = {'T', 'T', 'S', 'T', 'R', 'E', 'A', 'M'},
        .row_bytes = static_cast<uint32_t>(row_bytes_),
        .schema_bytes = static_cast<uint32_t>(schema_.size()),
        .first = written_,
        .capacity = (file_bytes_ - STREAM_DATA_OFFSET) / row_bytes_};
    std::memcpy(static_cast<std::byte*>(base) + sizeof(StreamHeader), schema_.data(), schema_.size());
    std::filesystem::rename(hidden, target);
    if (number_ >= kept_files_) {
        // Usually the reader took it long ago.
        std::error_code missing;
        std::filesystem::remove(fmt::format("{}.{:06}", path_.string(), number_ - kept_files_), missing);
    }
    number_++;
    return {};
}

void StreamWriter::close_file() {
    header_->done.store(1, std::memory_order_release);
    munmap(header_, file_bytes_);
    header_ = nullptr;
}

void StreamWriter::append(std::span<const std::byte> rows) {
    std::scoped_lock lock(mutex_);
    while (!rows.empty() && header_ != nullptr) {
        const uint64_t count = header_->count.load(std::memory_order_relaxed);
        const uint64_t fit = std::min<uint64_t>(rows.size() / row_bytes_, header_->capacity - count);
        std::memcpy(
            reinterpret_cast<std::byte*>(header_) + STREAM_DATA_OFFSET + count * row_bytes_,
            rows.data(),
            fit * row_bytes_);
        header_->count.store(count + fit, std::memory_order_release);
        written_ += fit;
        rows = rows.subspan(fit * row_bytes_);
        if (count + fit == header_->capacity) {
            close_file();
            // The workload matters more than its recording, so a full filesystem only ends the stream.
            if (const std::string problem = open_file(); !problem.empty()) {
                log_warning(tt::LogMetal, "{}. Nothing more is recorded in this stream.", problem);
            }
        }
    }
}

void StreamWriter::close() {
    std::scoped_lock lock(mutex_);
    if (header_ != nullptr) {
        close_file();
    }
}

}  // namespace tt::tt_metal::flight_recorder
