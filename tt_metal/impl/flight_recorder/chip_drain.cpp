// SPDX-FileCopyrightText: © 2026 Tenstorrent AI ULC
//
// SPDX-License-Identifier: Apache-2.0

#include "impl/flight_recorder/chip_drain.hpp"

#include <pthread.h>

#include <algorithm>
#include <bit>
#include <chrono>
#include <cmath>
#include <cstring>
#include <limits>
#include <map>
#include <string>

#include <fmt/format.h>
#include <tt-logger/tt-logger.hpp>
#include <tt-metalium/experimental/flight_recorder.hpp>
#include <tt_stl/assert.hpp>

#include "device/device_impl.hpp"
#include "impl/context/metal_env_impl.hpp"
#include "llrt/hal.hpp"
#include "llrt/tt_cluster.hpp"

namespace tt::tt_metal::flight_recorder {

using experimental::flight_recorder::now_ns;
using ::flight_recorder::Control;
using ::flight_recorder::OpRecord;
using ::flight_recorder::TRACE_MARKS;

namespace {

constexpr uint64_t FINAL_READ_NS = 5'000'000'000;
constexpr uint64_t QUIET_NS = 2'000'000'000;

bool valid(const OpRecord& record, uint64_t index) {
    std::array<uint32_t, sizeof(OpRecord) / sizeof(uint32_t)> words;
    std::memcpy(words.data(), &record, sizeof(record));
    uint32_t check = 0;
    for (const uint32_t word : words) {
        check ^= word;
    }
    return record.sequence == static_cast<uint16_t>(index) && ((check ^ (check >> 16)) & 0xFFFF) == 0 &&
           (record.flags & 0x1F) != 0;
}

}  // namespace

ChipDrain::ChipDrain(Recorder& recorder, MetalEnvImpl& env, Device& device, size_t index) :
    ring_(recorder.ring()),
    sampler_(recorder.sampler()),
    cluster_(env.get_cluster()),
    chip_(device.id()),
    index_(index) {
    const auto& hal = env.get_hal();
    control_address_ = hal.get_dev_addr(HalProgrammableCoreType::TENSIX, HalL1MemAddrType::PROFILER);
    enable_cores(
        device, hal.get_dev_addr(HalDramMemAddrType::PROFILER), hal.get_dev_size(HalDramMemAddrType::PROFILER));
    const bool remote = cluster_.get_cluster_desc()->is_chip_remote(chip_);
    clock_ = std::make_unique<ChipClock>(
        ring_, cluster_, tt_cxy_pair(chip_, cores_.front().virtual_core), control_address_, remote);
    const CoreCoord grid = device.logical_grid_size();
    recorder.define(fmt::format(
        R"({{"kind":"chip","time_ns":{},"chip":{},"remote":{},"cores_x":{},"cores_y":{},"ring_records":{},"aiclk_mhz":{},"clock_offset":{},"clock_offset_error":{}}})",
        now_ns(),
        chip_,
        remote,
        grid.x,
        grid.y,
        ring_records_,
        cluster_.get_device_aiclk(chip_),
        clock_->offset(),
        clock_->offset_error()));
    thread_ = std::thread([this] { run(); });
}

ChipDrain::~ChipDrain() {
    {
        std::scoped_lock lock(mutex_);
        stop_ = true;
    }
    wake_.notify_all();
    thread_.join();
    log_info(
        tt::LogMetal,
        "Flight recorder chip {}: {} records read, {} skipped by the budget, {} lost, {} invalid",
        chip_,
        telemetry_.read,
        telemetry_.skipped,
        telemetry_.lost,
        telemetry_.invalid);
}

void ChipDrain::enable_cores(Device& device, uint64_t region, uint64_t region_bytes) {
    const CoreCoord grid = device.logical_grid_size();
    const uint32_t banks = device.num_dram_channels();
    const uint32_t per_bank = (grid.x * grid.y + banks - 1) / banks;
    TT_FATAL(
        region_bytes / per_bank >= sizeof(OpRecord) * 1024,
        "The flight recorder needs the DRAM profiler region, which only a Tracy build reserves ({} bytes per bank)",
        region_bytes);
    ring_records_ = std::bit_floor(static_cast<uint32_t>(region_bytes / per_bank / sizeof(OpRecord)));

    for (uint32_t y = 0; y < grid.y; y++) {
        for (uint32_t x = 0; x < grid.x; x++) {
            const auto index = static_cast<uint32_t>(cores_.size());
            Core core{
                .logical = {x, y},
                .virtual_core = device.virtual_core_from_logical_core({x, y}, CoreType::WORKER),
                .bank = index % banks,
                .address = region + static_cast<uint64_t>(index / banks) * ring_records_ * sizeof(OpRecord)};
            Control control{};
            control.ring_mask = ring_records_ - 1;
            control.dram_bank = core.bank;
            control.dram_address = static_cast<uint32_t>(core.address);
            write_control(core, control, offsetof(Control, ring_mask), offsetof(Control, ping));
            control.enabled = ::flight_recorder::ENABLED;
            write_control(core, control, offsetof(Control, enabled), offsetof(Control, ring_mask));
            cores_.push_back(core);
        }
    }
}

void ChipDrain::write_control(const Core& core, const Control& control, size_t from, size_t to) {
    cluster_.write_core(
        reinterpret_cast<const std::byte*>(&control) + from,
        static_cast<uint32_t>(to - from),
        tt_cxy_pair(chip_, core.virtual_core),
        control_address_ + from);
}

void ChipDrain::read_l1(const Core& core, void* target, uint32_t size, uint64_t address) {
    cluster_.read_core(target, size, tt_cxy_pair(chip_, core.virtual_core), address);
}

void ChipDrain::run() {
    pthread_setname_np(pthread_self(), fmt::format("tt-flight-{}", chip_).c_str());
    uint64_t next_poll = 0;
    uint64_t next_telemetry = 0;
    uint64_t last = now_ns();
    double allowance = 0;
    bool stopping = false;
    while (!stopping) {
        {
            std::unique_lock lock(mutex_);
            stopping = wake_.wait_for(lock, std::chrono::nanoseconds(clock_->interval_ns()), [this] { return stop_; });
        }
        clock_->sample(stopping);
        const uint64_t now = now_ns();
        if (now < next_poll && !stopping) {
            continue;
        }
        next_poll = now + ring_.header().poll_us.load(std::memory_order_relaxed) * 1000;
        const auto rate = static_cast<double>(ring_.header().device_bytes_per_second.load(std::memory_order_relaxed));
        // Two seconds of saved allowance cover a whole step of the largest models at low rates.
        allowance = std::min(allowance + rate * static_cast<double>(now - last) * 1e-9, rate * 2);
        last = now;
        if (rate > 0) {
            poll_control();
            update_period(now, rate);
            uint64_t bytes = stopping ? drain_rest(now) : drain(allowance);
            if (!stopping && became_quiet(now)) {
                bytes += drain_newest(std::max(allowance, 1e6));
                report_running();
            }
            allowance -= static_cast<double>(bytes);
        }
        if (now >= next_telemetry || stopping) {
            write_telemetry();
            next_telemetry = now + 1'000'000'000;
        }
    }
}

void ChipDrain::poll_control() {
    const uint64_t start = now_ns();
    constexpr size_t from = offsetof(Control, composed);
    telemetry_.polls++;
    telemetry_.composed = 0;
    telemetry_.forced_pushes = 0;
    for (Core& core : cores_) {
        Control control;
        read_l1(core, reinterpret_cast<std::byte*>(&control) + from, sizeof(Control) - from, control_address_ + from);
        core.composed += static_cast<uint32_t>(control.composed - static_cast<uint32_t>(core.composed));
        core.pushed += static_cast<uint32_t>(control.pushed - static_cast<uint32_t>(core.pushed));
        telemetry_.busy_cycles += static_cast<uint32_t>(control.busy_cycles - core.busy_cycles);
        core.busy_cycles = control.busy_cycles;
        core.replays = control.trace_replays;
        core.running = control.running;
        core.in_op = control.started == control.composed + 1;
        std::copy(std::begin(control.trace_mark), std::end(control.trace_mark), core.marks.begin());
        telemetry_.composed += core.composed;
        telemetry_.forced_pushes += control.forced_pushes;
    }
    telemetry_.read_ns += now_ns() - start;
}

// Whether the chip just stopped finishing ops. The records before that moment explain a hang best.
bool ChipDrain::became_quiet(uint64_t now) {
    if (telemetry_.composed != quiet_at_) {
        quiet_at_ = telemetry_.composed;
        quiet_since_ = now;
        quiet_reported_ = false;
        return false;
    }
    if (quiet_reported_ || quiet_at_ == 0 || now - quiet_since_ < QUIET_NS) {
        return false;
    }
    quiet_reported_ = true;
    return true;
}

// Names the ops that started and did not finish, and the RISCs that still run them on each core.
void ChipDrain::report_running() {
    struct Hung {
        uint64_t cores = 0;
        std::string where;
    };
    std::map<uint32_t, Hung> programs;
    for (const Core& core : cores_) {
        if (!core.in_op) {
            continue;
        }
        std::array<::flight_recorder::RiscSlot, ::flight_recorder::NUM_RISCS> slots;
        read_l1(
            core,
            slots.data(),
            sizeof(slots),
            control_address_ + ::flight_recorder::STAGING_OFFSET + offsetof(::flight_recorder::Staging, riscs));
        Hung& hung = programs[core.running];
        hung.cores++;
        hung.where += fmt::format("{}{},{}:", hung.where.empty() ? "" : " ", core.logical.x, core.logical.y);
        for (size_t risc = 0; risc < slots.size(); risc++) {
            if (static_cast<int32_t>(slots[risc].start - slots[risc].end) > 0) {
                hung.where += "BN012"[risc];
            }
        }
    }
    for (const auto& [program, hung] : programs) {
        log_warning(
            tt::LogMetal,
            "Flight recorder: chip {} has run program {} on {} cores for over {} s",
            chip_,
            program,
            hung.cores,
            QUIET_NS / 1'000'000'000);
        experimental::flight_recorder::instant(
            "chip.stalled", {static_cast<uint64_t>(chip_), program, hung.cores}, hung.where);
    }
}

// Drops what the device already overwrote, keeping a margin for records it writes during the read.
void ChipDrain::drop_overwritten(Core& core, uint64_t margin) {
    const uint64_t kept = ring_records_ - margin;
    if (core.composed > core.next + kept) {
        const uint64_t first = core.composed - kept;
        telemetry_.lost += first - core.next;
        core.next = first;
    }
}

// Chooses how many replays of a trace pass between sampled ones, from what the chip records and what the budget
// and the link carry.
void ChipDrain::update_period(uint64_t now, double rate) {
    const double seconds = static_cast<double>(now - demand_since_) * 1e-9;
    if (seconds < 0.25) {
        return;
    }
    const double demand = static_cast<double>(telemetry_.composed - demand_from_) * sizeof(OpRecord) / seconds;
    demand_since_ = now;
    demand_from_ = telemetry_.composed;
    // Leave a third of the link free: a step must arrive before the device overwrites it.
    const double link = copy_ns_ > 0 ? static_cast<double>(copy_bytes_) / copy_ns_ * 1e9 * 2 / 3 : rate;
    const double ratio = demand / std::max(std::min(rate, link), 1.0);
    const uint32_t needed = ratio <= 1 ? 1 : std::bit_ceil(static_cast<uint32_t>(std::ceil(std::min(ratio, 1e6))));
    // Shrink only when clearly too long, so a demand near a boundary does not flip the period.
    if (needed > period_ || ratio < period_ * 0.4) {
        period_ = needed;
    }
    sampler_.set_period(index_, std::max(period_, ring_.header().replay_period.load(std::memory_order_relaxed)));
}

uint64_t ChipDrain::drain(double allowance) {
    uint64_t pending = 0;
    uint64_t deepest = 0;
    for (const Core& core : cores_) {
        pending += (core.pushed - core.next) * sizeof(OpRecord);
        deepest = std::max(deepest, core.composed - core.next);
    }
    if (pending == 0) {
        return 0;
    }
    if (sampler_.period() <= 1 && static_cast<double>(pending) <= allowance) {
        return drain_all();
    }
    const uint32_t replays = started_replays();
    if (replays < 2 || replays == replays_at_last_drain_) {
        // Without trace replays to sample by, keep the newest records of an eager workload.
        return deepest < ring_records_ / 2 || allowance <= 0 ? 0 : drain_newest(allowance);
    }
    return drain_sampled(replays);
}

uint64_t ChipDrain::drain_all() {
    uint64_t bytes = 0;
    for (Core& core : cores_) {
        // Cores stop at different ops here, so a later sampled read has to finish the replays they are in.
        read_whole_until_ = std::max(read_whole_until_, core.replays);
        bytes += read(core, {core.next, core.pushed}, 0);
    }
    return bytes;
}

// Reads the sampled replays that every core has finished, oldest first. A replay ends where the next one starts.
uint64_t ChipDrain::drain_sampled(uint32_t replays, uint64_t deadline) {
    std::vector<Range> ranges;
    uint64_t bytes = 0;
    for (uint32_t replay = std::max(last_replay_ + 1, oldest_mark()); replay < replays; replay++) {
        if (replay <= read_whole_until_ || sampler_.sampled(replay)) {
            if (now_ns() > deadline || !replay_ranges(replay, ranges)) {
                break;
            }
            for (size_t i = 0; i < cores_.size(); i++) {
                bytes += read(cores_[i], ranges[i], 3);
            }
        }
        last_replay_ = replay;
        replays_at_last_drain_ = replays;
    }
    return bytes;
}

// The newest trace replay that has reached every core, or 0.
uint32_t ChipDrain::started_replays() const {
    uint32_t replays = std::numeric_limits<uint32_t>::max();
    for (const Core& core : cores_) {
        if (core.composed != 0) {
            replays = std::min(replays, core.replays);
        }
    }
    return replays == std::numeric_limits<uint32_t>::max() ? 0 : replays;
}

// The oldest trace replay whose mark no core has overwritten.
uint32_t ChipDrain::oldest_mark() const {
    uint32_t newest = 0;
    for (const Core& core : cores_) {
        newest = std::max(newest, core.replays);
    }
    return newest >= TRACE_MARKS ? newest - TRACE_MARKS + 1 : 1;
}

// The index of the first record a core wrote after `replay` arrived. Marks hold the low 32 bits of `composed`. A
// replay that arrives while the host reads the control block may leave a mark ahead of it.
uint64_t ChipDrain::mark(const Core& core, uint32_t replay) {
    const uint32_t low = core.marks[replay % TRACE_MARKS];
    return core.composed + static_cast<int32_t>(low - static_cast<uint32_t>(core.composed));
}

// Finds each core's records between two trace replays. Returns false when some are not in DRAM yet.
bool ChipDrain::replay_ranges(uint32_t replay, std::vector<Range>& ranges) const {
    ranges.clear();
    for (const Core& core : cores_) {
        Range range{core.pushed, core.pushed};
        if (core.composed != 0) {
            range = {mark(core, replay), mark(core, replay + 1)};
        }
        if (range.end > core.pushed) {
            return false;
        }
        ranges.push_back(range);
    }
    return true;
}

// Reads the same number of records from every core, or fewer to start at a trace replay.
uint64_t ChipDrain::drain_newest(double allowance) {
    const uint64_t share =
        std::min<uint64_t>(static_cast<uint64_t>(allowance) / sizeof(OpRecord) / cores_.size(), ring_records_ / 2);
    const uint32_t replays = started_replays();
    uint32_t start = oldest_mark();
    while (start <= replays && std::any_of(cores_.begin(), cores_.end(), [&](const Core& core) {
               return core.composed != 0 && mark(core, start) + share < core.pushed;
           })) {
        start++;
    }
    uint64_t bytes = 0;
    for (Core& core : cores_) {
        const bool replay_fits = start <= replays && core.composed != 0;
        const uint64_t begin = replay_fits ? mark(core, start) : core.pushed - std::min(core.pushed, share);
        bytes += read(core, {std::max(core.next, begin), core.pushed}, 0);
    }
    return bytes;
}

// Reads what is left while the chip closes. When that takes too long, whole replays come first and then the newest
// records, because half of an op's cores say little about the op.
uint64_t ChipDrain::drain_rest(uint64_t start) {
    const uint64_t deadline = start + FINAL_READ_NS;
    uint64_t pending = 0;
    for (const Core& core : cores_) {
        pending += (core.pushed - core.next) * sizeof(OpRecord);
    }
    const double speed = copy_ns_ > 0 ? static_cast<double>(copy_bytes_) / copy_ns_ : 0.01;  // bytes per ns
    if (static_cast<double>(pending) <= speed * FINAL_READ_NS) {
        return drain_all();
    }
    uint64_t bytes = drain_sampled(started_replays(), deadline);
    const uint64_t now = now_ns();
    if (now < deadline) {
        bytes += drain_newest(speed * (deadline - now));
    }
    for (const Core& core : cores_) {
        telemetry_.skipped += core.pushed - core.next;
    }
    return bytes;
}

void ChipDrain::copy_from_dram(const Core& core, const Range& range) {
    const uint64_t start = now_ns();
    records_.resize(range.end - range.begin);
    uint64_t index = range.begin;
    while (index < range.end) {
        const uint64_t slot = index % ring_records_;
        const uint64_t count = std::min(range.end - index, ring_records_ - slot);
        cluster_.read_dram_vec(
            records_.data() + (index - range.begin),
            static_cast<uint32_t>(count * sizeof(OpRecord)),
            chip_,
            core.bank,
            core.address + slot * sizeof(OpRecord));
        index += count;
    }
    copy_bytes_ += records_.size() * sizeof(OpRecord);
    copy_ns_ += now_ns() - start;
}

uint64_t ChipDrain::read(Core& core, Range range, uint32_t boundary) {
    // Reading a whole step from a remote chip takes many clock intervals.
    if (clock_->due()) {
        clock_->sample();
    }
    if (range.begin > core.next) {
        telemetry_.skipped += range.begin - core.next;
        core.next = range.begin;
    }
    drop_overwritten(core, ring_records_ / 16);
    if (core.next > range.begin) {
        boundary &= ~1u;
        range.begin = core.next;
    }
    if (range.begin >= range.end) {
        return 0;
    }
    const uint64_t start = now_ns();
    copy_from_dram(core, range);
    // `pushed` may become visible before the posted writes land; one more read settles that.
    const auto all_valid = [&] {
        for (size_t i = 0; i < records_.size(); i++) {
            if (!valid(records_[i], range.begin + i)) {
                return false;
            }
        }
        return true;
    };
    if (!all_valid()) {
        copy_from_dram(core, range);
    }
    telemetry_.read_ns += now_ns() - start;
    core.next = range.end;

    const uint64_t limit = ring_.header().capacity / 8 / sizeof(OpRecord);
    size_t i = 0;
    while (i < records_.size()) {
        if (!valid(records_[i], range.begin + i)) {
            telemetry_.invalid++;
            i++;
            continue;
        }
        size_t end = i + 1;
        while (end < records_.size() && end - i < limit && valid(records_[end], range.begin + end)) {
            end++;
        }
        const RecordsMessage message{
            .header = {.size = 0, .type = MessageType::Records, .time_ns = now_ns()},
            .chip = static_cast<uint32_t>(chip_),
            .x = static_cast<uint16_t>(core.logical.x),
            .y = static_cast<uint16_t>(core.logical.y),
            .first = range.begin + i,
            .count = static_cast<uint32_t>(end - i),
            .boundary = (i == 0 ? boundary & 1 : 0) | (end == records_.size() ? boundary & 2 : 0)};
        ring_.write(bytes_of(message), std::as_bytes(std::span(records_).subspan(i, end - i)));
        telemetry_.read += end - i;
        i = end;
    }
    const uint64_t bytes = records_.size() * sizeof(OpRecord);
    telemetry_.bytes += bytes;
    return bytes;
}

void ChipDrain::write_telemetry() {
    telemetry_.header = {.size = 0, .type = MessageType::Telemetry, .time_ns = now_ns()};
    telemetry_.chip = static_cast<uint32_t>(chip_);
    telemetry_.cores = static_cast<uint32_t>(cores_.size());
    ring_.write(bytes_of(telemetry_));
}

}  // namespace tt::tt_metal::flight_recorder
