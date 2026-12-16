// SPDX-FileCopyrightText: © 2026 Tenstorrent AI ULC
//
// SPDX-License-Identifier: Apache-2.0

#include "impl/flight_recorder/chip_reader.hpp"

#include <pthread.h>

#include <algorithm>
#include <array>
#include <bit>
#include <chrono>
#include <cmath>
#include <cstring>
#include <limits>

#include <fmt/format.h>
#include <tt-logger/tt-logger.hpp>
#include <tt-metalium/experimental/flight_recorder.hpp>
#include <tt_stl/assert.hpp>

#include "device/device_impl.hpp"
#include "impl/context/metal_env_impl.hpp"
#include "llrt/hal.hpp"
#include "llrt/tt_cluster.hpp"
#include <tt-umd/firmware/firmware_info_provider.hpp>
#include <tt-umd/types/wormhole_telemetry.hpp>

namespace tt::tt_metal::flight_recorder {

using experimental::flight_recorder::now_ns;
using ::flight_recorder::Control;
using ::flight_recorder::OpRecord;
using ::flight_recorder::Progress;
using ::flight_recorder::REPLAY_MARKS;

namespace {

constexpr uint64_t CLOCK_NS = 5'000'000;
constexpr uint64_t SLOT_NS = 50'000'000;
constexpr uint64_t QUIET_NS = 2'000'000'000;
constexpr uint64_t TAIL_RECORDS = 2048;  // of each core; the tails of all chips must fit in the record stream's files
constexpr double PCIE_RATE = 1;          // bytes per ns, a guess until the first copy
constexpr double ETHERNET_RATE = 0.01;   // the same for a chip that answers through another one
constexpr double LINK_SHARE = 2.0 / 3;   // leave time for polls, clock readings and a faster workload

// The live halves of a Tensix wall clock, as seen over the NoC.
constexpr uint64_t CLOCK_LOW_ADDRESS = 0xFFB121F0;
constexpr uint64_t CLOCK_HIGH_ADDRESS = 0xFFB121F4;

// Whether the XOR of all words, folded to `Word`, is zero.
template <typename Word>
bool is_intact(const std::byte* data, size_t bytes) {
    uint32_t check = 0;
    for (size_t i = 0; i < bytes; i += sizeof(uint32_t)) {
        uint32_t word = 0;
        std::memcpy(&word, data + i, sizeof(word));
        check ^= word;
    }
    return static_cast<Word>(sizeof(Word) == sizeof(check) ? check : check ^ (check >> 16)) == 0;
}

// Follows a 32-bit counter of the device in 64 bits.
uint64_t extend(uint64_t known, uint32_t low) {
    return known + static_cast<int32_t>(low - static_cast<uint32_t>(known));
}

uint64_t join(uint32_t high, uint32_t low) { return static_cast<uint64_t>(high) << 32 | low; }

}  // namespace

bool is_chosen(uint64_t slot, uint32_t level) {
    // One half of each block of 2^level slots is chosen, then one half of that half, down to one slot.
    for (uint32_t bit = level; bit-- > 0;) {
        uint64_t hash = ((slot >> (bit + 1)) + bit + 1) * 0x9E3779B97F4A7C15;
        hash = (hash ^ (hash >> 30)) * 0xBF58476D1CE4E5B9;
        if (((hash >> 40) & 1) != ((slot >> bit) & 1)) {
            return false;
        }
    }
    return true;
}

ChipReader::ChipReader(Recorder& recorder, MetalEnvImpl& env, Device& device, uint8_t opening) :
    recorder_(recorder),
    cluster_(env.get_cluster()),
    chip_(device.id()),
    opening_(opening),
    record_bytes_(sizeof(OpRecord) * std::min(level(), 2u)) {
    const auto& hal = env.get_hal();
    control_address_ = hal.get_dev_addr(HalProgrammableCoreType::TENSIX, HalL1MemAddrType::PROFILER);
    subordinates_address_ = hal.get_dev_addr(HalProgrammableCoreType::TENSIX, HalL1MemAddrType::MAILBOX) +
                            hal.get_dev_msgs_factory(HalProgrammableCoreType::TENSIX)
                                .offset_of<dev_msgs::mailboxes_t>(dev_msgs::mailboxes_t::Field::subordinate_sync);
    telemetry_.opening = opening_;
    telemetry_.chip = static_cast<uint32_t>(chip_);
    const uint64_t region = hal.get_dev_addr(HalDramMemAddrType::PROFILER);
    const uint64_t region_bytes = hal.get_dev_size(HalDramMemAddrType::PROFILER);
    const uint64_t sample_bytes = is_sampling() ? SAMPLE_RING_BYTES : 0;
    TT_FATAL(region_bytes > sample_bytes, "Sampling needs a DRAM profiler region above {} bytes", sample_bytes);
    enable_cores(device, region, region_bytes - sample_bytes);
    recorder.define(fmt::format(
        R"({{"kind":"chip","time_ns":{},"opening":{},"chip":{},"cores":{},"ring_records":{},"aiclk_mhz":{}}})",
        now_ns(),
        opening_,
        chip_,
        cores_.size(),
        ring_records_,
        cluster_.get_device_aiclk(chip_)));
    if (sample_bytes != 0) {
        samplers_ = std::make_unique<Samplers>(recorder, env, device, opening, region + region_bytes);
    }
    thread_ = std::thread([this] { run(); });
}

ChipReader::~ChipReader() {
    {
        std::scoped_lock lock(mutex_);
        stop_ = true;
    }
    wake_.notify_all();
    thread_.join();
    log_info(
        tt::LogMetal,
        "Flight recorder chip {}: read {} of {} records, {} overwritten, {} invalid",
        chip_,
        telemetry_.read,
        telemetry_.composed,
        telemetry_.overwritten,
        telemetry_.invalid);
}

void ChipReader::enable_cores(Device& device, uint64_t region, uint64_t region_bytes) {
    const CoreCoord grid = device.logical_grid_size();
    const uint32_t banks = device.num_dram_channels();
    const auto count = static_cast<uint32_t>(grid.x * grid.y);
    const uint32_t stride = count * sizeof(Progress);
    const uint64_t table_bytes = uint64_t{stride} * (REPLAY_MARKS + 1);
    const uint32_t rings = (count + banks - 1) / banks;  // in each bank, after the table
    TT_FATAL(
        region_bytes >= table_bytes + rings * record_bytes_ * 1024,
        "The flight recorder needs a larger DRAM profiler region than {} bytes: set "
        "TT_METAL_PROFILER_PROGRAM_SUPPORT_COUNT, and use a Tracy build",
        region_bytes);
    table_address_ = region;
    ring_records_ = std::bit_floor(static_cast<uint32_t>((region_bytes - table_bytes) / rings / record_bytes_));
    // An earlier process may have left rows that still look right.
    const std::vector<std::byte> empty(table_bytes);
    cluster_.write_dram_vec(empty.data(), static_cast<uint32_t>(table_bytes), chip_, 0, table_address_);
    cluster_.dram_barrier(chip_);

    for (uint32_t index = 0; index < count; index++) {
        const CoreCoord logical{index % grid.x, index / grid.x};
        const Core& core = cores_.emplace_back(Core{
            .logical = logical,
            .virtual_core = device.virtual_core_from_logical_core(logical, CoreType::WORKER),
            .bank = index % banks,
            .address = region + table_bytes + (uint64_t{index / banks} * ring_records_ * record_bytes_)});
        const Control control{
            .enabled = ::flight_recorder::ENABLED,
            .ring_mask = ring_records_ - 1,
            .ring_bank = core.bank,
            .ring_address = static_cast<uint32_t>(core.address),
            .table_address = static_cast<uint32_t>(table_address_ + index * sizeof(Progress)),
            .table_stride = stride};
        const auto write = [&](size_t from, size_t to) {
            cluster_.write_core(
                reinterpret_cast<const std::byte*>(&control) + from,
                static_cast<uint32_t>(to - from),
                tt_cxy_pair(chip_, core.virtual_core),
                control_address_ + from);
        };
        write(offsetof(Control, ring_mask), offsetof(Control, running));
        write(offsetof(Control, enabled), offsetof(Control, ring_mask));
    }
}

void ChipReader::run() {
    pthread_setname_np(pthread_self(), fmt::format("tt-flight-{}", chip_).c_str());
    uint64_t slot = 0;
    uint64_t polled_ns = now_ns();
    uint64_t active_ns = polled_ns;  // when a core last finished an op
    uint64_t composed = 0;
    bool reading = false;
    bool quiet = false;
    for (bool closing = false; !closing;) {
        {
            std::unique_lock lock(mutex_);
            closing = wake_.wait_for(lock, std::chrono::nanoseconds(CLOCK_NS), [this] { return stop_; });
        }
        sample_clock();
        if (now_ns() / SLOT_NS == slot && !closing) {
            continue;
        }
        slot = now_ns() / SLOT_NS;
        poll();
        const uint64_t now = now_ns();
        if (telemetry_.composed != composed) {
            composed = telemetry_.composed;
            active_ns = now;
            quiet = false;
        }
        update_level(now - polled_ns);
        polled_ns = now;
        finish_replays(closing);
        if (reading) {
            // What the link cannot carry before the cores overwrite it would also cost the next slots their time.
            const double part = 0.9 / (1 + demand_ / link_rate());
            read_records(static_cast<uint64_t>(ring_records_ * part));
            read_samples(part);
        }
        if (closing || (!quiet && now - active_ns > QUIET_NS && telemetry_.composed != 0)) {
            // What ran last explains a hang best, and an idle chip has time to send it.
            read_records(std::min<uint64_t>(TAIL_RECORDS, ring_records_));
            quiet = true;
            report_stall();
        }
        const bool was_reading = reading;
        reading = is_chosen(now_ns() / SLOT_NS, level_);
        if (reading && !(was_reading && now_ns() / SLOT_NS == slot)) {
            poll();
            stretch_++;
            stretch_begin_ = sample_clock();
            for (Core& core : cores_) {
                core.next = core.pushed;
            }
            if (samplers_ != nullptr) {
                samplers_->skip();
            }
        }
        read_condition();
        telemetry_.time_ns = now;
        recorder_.telemetry.append(telemetry_);
        for (StreamWriter* stream : recorder_.streams) {
            stream->turn_page(now);
        }
    }
}

uint64_t ChipReader::sample_clock() {
    const tt_cxy_pair target(chip_, cores_.front().virtual_core);
    const auto read = [&](uint64_t address) {
        uint32_t value = 0;
        cluster_.read_reg(&value, target, address);
        return value;
    };
    ClockRow row{.opening = opening_, .chip = static_cast<uint32_t>(chip_)};
    uint32_t high = 0;
    uint32_t low = 0;
    do {
        high = read(CLOCK_HIGH_ADDRESS);
        row.before_ns = now_ns();
        low = read(CLOCK_LOW_ADDRESS);
        row.after_ns = now_ns();
    } while (read(CLOCK_HIGH_ADDRESS) != high);
    row.cycles = join(high, low);
    recorder_.clocks.append(row);
    if (samplers_ != nullptr) {
        samplers_->keep_alive();
    }
    clock_read_ns_ = row.after_ns;
    return row.cycles;
}

std::vector<Progress> ChipReader::read_table(uint32_t row, uint32_t rows) {
    std::vector<Progress> table(rows * cores_.size());
    const size_t stride = cores_.size() * sizeof(Progress);
    cluster_.read_dram_vec(table.data(), static_cast<uint32_t>(rows * stride), chip_, 0, table_address_ + row * stride);
    for (Progress& entry : table) {
        if (!is_intact<uint32_t>(reinterpret_cast<const std::byte*>(&entry), sizeof(entry))) {
            entry = {};  // the core was writing it
        }
    }
    return table;
}

void ChipReader::poll() {
    const uint64_t start = now_ns();
    const std::vector<Progress> table = read_table(REPLAY_MARKS, 1);
    for (size_t i = 0; i < cores_.size(); i++) {
        Core& core = cores_[i];
        const Progress& entry = table[i];
        if (entry.composed == 0 && entry.replay == 0) {
            continue;
        }
        const uint64_t composed = extend(core.composed, entry.composed);
        telemetry_.composed += composed - core.composed;
        telemetry_.busy_cycles += static_cast<uint32_t>(entry.busy - core.busy);
        core.composed = composed;
        core.pushed = extend(core.pushed, entry.pushed);
        core.replay = std::max(core.replay, entry.replay);
        core.busy = entry.busy;
        core.last_end = join(entry.end_hi, entry.end_lo);
    }
    if (samplers_ != nullptr) {
        samplers_->poll();
    }
    telemetry_.read_ns += now_ns() - start;
}

void ChipReader::finish_replays(bool closing) {
    const auto count = static_cast<uint32_t>(cores_.size());
    uint32_t newest = 0;
    for (uint32_t row = next_replay_ % REPLAY_MARKS;; row = next_replay_ % REPLAY_MARKS) {
        // Two neighboring rows describe one replay. The newest row of any core says how far to look ahead.
        const uint32_t rows = std::min<uint32_t>(REPLAY_MARKS - row, std::clamp(newest + 1 - next_replay_, 2u, 64u));
        std::vector<Progress> table = read_table(row, rows);
        if (rows == 1) {
            const std::vector<Progress> wrapped = read_table(0, 1);
            table.insert(table.end(), wrapped.begin(), wrapped.end());
        }
        const uint32_t before = next_replay_;
        for (size_t at = 0; at + 2 * count <= table.size(); at += count, next_replay_++) {
            ReplayRow replay{
                .begin = std::numeric_limits<uint64_t>::max(),
                .replay = next_replay_,
                .opening = opening_,
                .chip = static_cast<uint32_t>(chip_)};
            bool arrived = true;
            bool ended = true;
            for (uint32_t i = 0; i < count; i++) {
                const Progress& mark = table[at + i];
                Progress next = table[at + count + i];
                newest = std::max({newest, mark.replay, next.replay});
                arrived = arrived && mark.replay == next_replay_;
                if (next.replay != next_replay_ + 1 && closing) {
                    const Core& core = cores_[i];  // the last replay ends with the workload
                    next = {.replay = next_replay_ + 1, .composed = static_cast<uint32_t>(core.composed)};
                    next.end_lo = static_cast<uint32_t>(core.last_end);
                    next.end_hi = static_cast<uint16_t>(core.last_end >> 32);
                }
                ended = ended && next.replay == next_replay_ + 1;
                replay.begin = std::min(replay.begin, join(mark.now_hi, mark.now_lo));
                if (next.composed != mark.composed) {
                    replay.end = std::max(replay.end, join(next.end_hi, next.end_lo));
                    replay.records += next.composed - mark.composed;
                }
            }
            if (arrived && ended) {
                recorder_.replays.append(replay);
            } else if (newest <= next_replay_ + 1) {
                return;  // it still runs
            }
        }
        if (next_replay_ == before) {
            return;
        }
    }
}

uint64_t ChipReader::recorded_bytes() const {
    return telemetry_.composed * record_bytes_ + (samplers_ != nullptr ? samplers_->written_bytes() : 0);
}

void ChipReader::update_level(uint64_t elapsed_ns) {
    const uint64_t bytes = recorded_bytes() - seen_bytes_;
    seen_bytes_ += bytes;
    demand_ += (static_cast<double>(bytes) / static_cast<double>(elapsed_ns) - demand_) * 0.2;
    double supply = static_cast<double>(recorder_.bytes_per_second) * 1e-9;
    if (recorder_.halving_bytes != 0) {
        supply *= std::exp2(-static_cast<double>(copied_bytes_ / recorder_.halving_bytes));
    }
    supply = std::min(supply, link_rate() * LINK_SHARE);
    const double needed = demand_ > supply ? std::log2(demand_ / std::max(supply, 1e-9)) : 0;
    // Read more often only when clearly possible, so a demand near a boundary does not flip the level.
    if (needed > level_ || needed < level_ - 1.3) {
        level_ = static_cast<uint32_t>(std::min(std::ceil(needed), 30.0));
    }
}

double ChipReader::link_rate() const {
    if (copied_bytes_ > 0) {
        return static_cast<double>(copied_bytes_) / copy_ns_;
    }
    return cluster_.get_associated_mmio_device(chip_) == chip_ ? PCIE_RATE : ETHERNET_RATE;
}

void ChipReader::copy_from_dram(void* target, uint32_t bytes, uint32_t bank, uint64_t address) {
    const uint64_t start = now_ns();
    cluster_.read_dram_vec(target, bytes, chip_, bank, address);
    const uint64_t elapsed = now_ns() - start;
    copied_bytes_ += bytes;
    copy_ns_ += elapsed;
    telemetry_.read_ns += elapsed;
}

void ChipReader::read_samples(double part) {
    constexpr uint32_t PIECE_BYTES = 256 << 10;
    if (samplers_ == nullptr) {
        return;
    }
    samplers_->keep_latest(part);
    for (Samplers::Piece piece = samplers_->next(PIECE_BYTES); piece.rows != 0; piece = samplers_->next(PIECE_BYTES)) {
        copy_.resize(piece.rows * sizeof(::flight_recorder::SampleRow));
        copy_from_dram(copy_.data(), static_cast<uint32_t>(copy_.size()), piece.bank, piece.address);
        samplers_->take(piece, copy_.data(), telemetry_);
        if (now_ns() - clock_read_ns_ > CLOCK_NS) {
            sample_clock();
        }
    }
}

void ChipReader::read_condition() {
    auto* device = cluster_.get_driver()->get_chip(chip_)->get_tt_device();
    auto* firmware = device != nullptr ? device->get_firmware_info_provider() : nullptr;
    if (firmware == nullptr) {
        return;
    }
    telemetry_.aiclk_mhz = firmware->get_aiclk().value_or(0);
    telemetry_.power_w = firmware->get_tdp().value_or(0);
    telemetry_.current_a = firmware->get_tdc().value_or(0);
    telemetry_.core_mv = firmware->get_vcore().value_or(0);
    telemetry_.asic_mc = static_cast<uint32_t>(firmware->get_asic_temperature().value_or(0) * 1000);
    if (cluster_.arch() == tt::ARCH::WORMHOLE_B0) {
        telemetry_.throttler =
            device->get_firmware_telemetry_reader()->read_entry(tt::umd::wormhole::LegacyTelemetryTag::THROTTLER);
    }
}

void ChipReader::read_records(uint64_t limit) {
    const auto begin = [&](const Core& core) {
        return std::max(core.next, core.pushed - std::min(core.pushed, limit));
    };
    if (std::ranges::any_of(cores_, [&](const Core& core) { return begin(core) != core.next; })) {
        stretch_++;
        stretch_begin_ = 0;
        for (const Core& core : cores_) {
            if (begin(core) != core.next) {
                OpRecord first;
                const uint64_t slot = begin(core) % ring_records_;
                copy_from_dram(&first, sizeof(first), core.bank, core.address + slot * record_bytes_);
                stretch_begin_ = std::max(stretch_begin_, join(first.start_hi, first.start_lo));
            }
        }
    }
    for (Core& core : cores_) {
        read_records(core, begin(core), core.pushed);
        core.next = core.pushed;
        if (now_ns() - clock_read_ns_ > CLOCK_NS) {
            sample_clock();
        }
    }
}

void ChipReader::read_records(Core& core, uint64_t begin, uint64_t end) {
    copy_.resize((end - begin) * record_bytes_);
    const auto record = [&](uint64_t index) { return copy_.data() + (index - begin) * record_bytes_; };
    const auto is_valid = [&](uint64_t index) {
        uint16_t sequence = 0;
        std::memcpy(&sequence, record(index), sizeof(sequence));
        return sequence == static_cast<uint16_t>(index) && is_intact<uint16_t>(record(index), record_bytes_);
    };
    const auto copy = [&] {
        for (uint64_t index = begin; index < end;) {
            const uint64_t slot = index % ring_records_;
            const uint64_t count = std::min(end - index, ring_records_ - slot);
            copy_from_dram(
                record(index),
                static_cast<uint32_t>(count * record_bytes_),
                core.bank,
                core.address + slot * record_bytes_);
            index += count;
        }
        for (uint64_t index = begin; index < end; index++) {
            if (!is_valid(index)) {
                return false;
            }
        }
        return true;
    };
    if (begin == end) {
        return;
    }
    uint64_t oldest = 0;  // what the core had not overwritten when the copy was done
    if (!copy()) {
        poll();
        oldest = core.composed - std::min<uint64_t>(core.composed, ring_records_);
        if (oldest <= begin) {
            copy();  // the core's progress may become visible before its records do
        }
    }
    rows_.clear();
    uint32_t replay = core.replay;
    const size_t row_bytes = offsetof(RecordRow, record) + record_bytes_;
    rows_.resize((end - begin) * row_bytes);
    std::byte* out = rows_.data() + rows_.size();
    for (uint64_t index = end; index-- > begin;) {
        if (!is_valid(index)) {
            (index < oldest ? telemetry_.overwritten : telemetry_.invalid)++;
            continue;
        }
        RecordRow row{
            .index = static_cast<uint32_t>(index),
            .stretch = stretch_,
            .opening = opening_,
            .chip = static_cast<uint8_t>(chip_),
            .x = static_cast<uint8_t>(core.logical.x),
            .y = static_cast<uint8_t>(core.logical.y)};
        std::memcpy(&row.record, record(index), sizeof(row.record));
        // Records are in order, so counting back from the newest replay restores the number's high bits.
        replay -= static_cast<uint16_t>(replay - row.record.replay);
        row.replay = replay;
        if (join(row.record.start_hi, row.record.start_lo) < stretch_begin_) {
            break;
        }
        out -= row_bytes;
        std::memcpy(out, &row, sizeof(row));
        std::memcpy(out + sizeof(row), record(index) + sizeof(OpRecord), record_bytes_ - sizeof(OpRecord));
        telemetry_.read++;
    }
    recorder_.records.append(std::span(out, rows_.data() + rows_.size()));
}

// Writes which cores still run an op, and which of their RISCs have not returned.
void ChipReader::report_stall() {
    for (const Core& core : cores_) {
        const auto read = [&](auto& target, uint64_t address) {
            cluster_.read_core(&target, sizeof(target), tt_cxy_pair(chip_, core.virtual_core), address);
        };
        std::array<uint32_t, 2> op{};  // Control::running and Control::go
        read(op, control_address_ + offsetof(Control, running));
        if (op[0] == 0 || op[1] == 0) {
            continue;  // idle, or it has loaded an op that waits for the one that hangs
        }
        std::array<uint8_t, 4> others{};  // all but BRISC, which waits for them
        read(others, subordinates_address_);
        uint64_t running = 0;
        for (size_t risc = 0; risc < others.size(); risc++) {
            running |= uint64_t{others[risc] != dev_msgs::RUN_SYNC_MSG_DONE} << risc;
        }
        experimental::flight_recorder::instant(
            "chip.stalled", {static_cast<uint64_t>(chip_), op[0], core.logical.x << 8 | core.logical.y, running});
    }
}

}  // namespace tt::tt_metal::flight_recorder
