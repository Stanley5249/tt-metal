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

#include <fmt/format.h>
#include <tt-logger/tt-logger.hpp>
#include <tt-metalium/experimental/flight_recorder.hpp>
#include <tt_stl/assert.hpp>

namespace tt::tt_metal::flight_recorder {

StreamWriter::StreamWriter(
    std::filesystem::path path, size_t row_bytes, std::string_view columns, size_t file_bytes, uint32_t kept_files) :
    path_(std::move(path)),
    row_bytes_(row_bytes),
    columns_(columns),
    file_bytes_(file_bytes),
    kept_files_(kept_files),
    started_ns_(experimental::flight_recorder::now_ns()) {
    open_file();
    TT_FATAL(header_ != nullptr, "The flight recorder cannot write to {}", path_.parent_path().string());
}

void StreamWriter::open_file() {
    const std::string target = fmt::format("{}.{:06}", path_.string(), number_);
    // A reader sees the file only once its header is complete.
    const std::string hidden = path_.parent_path() / fmt::format(".{}", path_.filename().string());
    const int fd = open(hidden.c_str(), O_RDWR | O_CREAT | O_TRUNC | O_CLOEXEC, 0600);
    // Allocating now turns a full filesystem into an error here instead of a SIGBUS in some later write.
    void* base = MAP_FAILED;
    if (fd >= 0 && (errno = posix_fallocate(fd, 0, static_cast<off_t>(file_bytes_))) == 0) {
        base = mmap(nullptr, file_bytes_, PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0);
    }
    if (base == MAP_FAILED) {
        // The workload matters more than its recording, so this only ends the stream.
        log_warning(tt::LogMetal, "Flight recorder: no more rows in {}: {}", target, std::strerror(errno));
    }
    if (fd >= 0) {
        ::close(fd);
    }
    if (base == MAP_FAILED) {
        return;
    }
    header_ = new (base)
        StreamHeader{.magic = {'T', 'T', 'S', 'T', 'R', 'E', 'A', 'M'}, .row_bytes = row_bytes_, .first = written_};
    std::memcpy(header_ + 1, columns_.data(), columns_.size());
    std::filesystem::rename(hidden, target);
    if (number_ >= kept_files_) {
        // Usually the reader took it long ago.
        std::error_code missing;
        std::filesystem::remove(fmt::format("{}.{:06}", path_.string(), number_ - kept_files_), missing);
    }
    number_++;
    opened_ns_ = experimental::flight_recorder::now_ns();
}

void StreamWriter::close_file() {
    header_->done.store(1, std::memory_order_release);
    munmap(header_, file_bytes_);
    header_ = nullptr;
}

void StreamWriter::append(std::span<const std::byte> rows) {
    std::scoped_lock lock(mutex_);
    const uint64_t capacity = (file_bytes_ - STREAM_DATA_OFFSET) / row_bytes_;
    while (!rows.empty() && header_ != nullptr) {
        const uint64_t count = header_->count.load(std::memory_order_relaxed);
        const uint64_t fit = std::min<uint64_t>(rows.size() / row_bytes_, capacity - count);
        std::memcpy(
            reinterpret_cast<std::byte*>(header_) + STREAM_DATA_OFFSET + count * row_bytes_,
            rows.data(),
            fit * row_bytes_);
        header_->count.store(count + fit, std::memory_order_release);
        written_ += fit;
        rows = rows.subspan(fit * row_bytes_);
        if (count + fit == capacity) {
            close_file();
            open_file();
        }
    }
}

void StreamWriter::turn_page(uint64_t now_ns) {
    std::scoped_lock lock(mutex_);
    const uint64_t age = std::max<uint64_t>(2'000'000'000, (now_ns - started_ns_) / 200);
    if (header_ != nullptr && header_->count.load(std::memory_order_relaxed) != 0 && now_ns - opened_ns_ > age) {
        close_file();
        open_file();
    }
}

void StreamWriter::close() {
    std::scoped_lock lock(mutex_);
    if (header_ != nullptr) {
        close_file();
    }
}

}  // namespace tt::tt_metal::flight_recorder
