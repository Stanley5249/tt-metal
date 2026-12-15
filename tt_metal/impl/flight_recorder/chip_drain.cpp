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
using ::flight_recorder::Staging;
using ::flight_recorder::STAGING_OFFSET;
using ::flight_recorder::TRACE_MARKS;
using ::flight_recorder::TraceMark;

namespace {

constexpr uint64_t FINAL_READ_NS = 5'000'000'000;
constexpr uint64_t QUIET_NS = 2'000'000'000;
// A chip that got no replay for this long is doing something else, such as ops outside of a trace.
constexpr uint64_t TAIL_NS = 200'000'000;
// What makes a replay worth reading after the fact, and the share of the budget that such replays may use.
constexpr double SLOW = 1.5;
constexpr double SLOW_SHARE = 0.25;
constexpr double CYCLES_PER_NS = 1.0;  // about the clock of a busy chip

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

ChipDrain::ChipDrain(Recorder& recorder, MetalEnvImpl& env, Device& device, size_t index, uint8_t opening) :
    recorder_(recorder), cluster_(env.get_cluster()), chip_(device.id()), index_(index), opening_(opening) {
    const auto& hal = env.get_hal();
    control_address_ = hal.get_dev_addr(HalProgrammableCoreType::TENSIX, HalL1MemAddrType::PROFILER);
    enable_cores(
        device, hal.get_dev_addr(HalDramMemAddrType::PROFILER), hal.get_dev_size(HalDramMemAddrType::PROFILER));
    const bool remote = cluster_.get_cluster_desc()->is_chip_remote(chip_);
    clock_ = std::make_unique<ChipClock>(
        recorder.clocks, cluster_, tt_cxy_pair(chip_, cores_.front().virtual_core), control_address_, opening, remote);
    const CoreCoord grid = device.logical_grid_size();
    recorder.define(fmt::format(
        R"({{"kind":"chip","time_ns":{},"opening":{},"chip":{},"remote":{},"cores_x":{},"cores_y":{},"ring_records":{},"aiclk_mhz":{},"clock_offset":{},"clock_offset_error":{}}})",
        now_ns(),
        opening_,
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
    const Settings& settings = recorder_.settings();
    uint64_t next_poll = 0;
    uint64_t next_telemetry = 0;
    uint64_t last = now_ns();
    bool closing = false;
    while (!closing) {
        {
            std::unique_lock lock(mutex_);
            closing = wake_.wait_for(lock, std::chrono::nanoseconds(clock_->interval_ns()), [this] { return stop_; });
        }
        clock_->sample(closing);
        const uint64_t now = now_ns();
        if (now < next_poll && !closing) {
            continue;
        }
        const auto rate = static_cast<double>(settings.device_bytes_per_second.load(std::memory_order_relaxed));
        // Two seconds of saved allowance cover a whole step of the largest models at low rates.
        const double earned = rate * static_cast<double>(now - last) * 1e-9;
        allowance_ = std::min(allowance_ + earned, rate * 2);
        slow_allowance_ = std::min(slow_allowance_ + earned * SLOW_SHARE, rate * 2 * SLOW_SHARE);
        if (rate > 0) {
            const uint32_t before = newest_mark();
            poll_control();
            poll_ns_ = next_interval(now - last, newest_mark() - before, settings);
            update_period(now, rate);
            finish_replays(now, closing);
            read_tail(now, closing);
            if (!closing && became_quiet(now)) {
                report_running();
            }
        }
        last = now;
        next_poll = now + poll_ns_;
        if (now >= next_telemetry || closing) {
            write_telemetry();
            next_telemetry = now + 1'000'000'000;
        }
    }
}

// A poll reads every core, which takes 17 ms on a chip behind Ethernet. So poll no more often than the marks need:
// again before replays overwrite half of them.
uint64_t ChipDrain::next_interval(uint64_t elapsed_ns, uint32_t replays, const Settings& settings) {
    const uint64_t longest = settings.poll_us.load(std::memory_order_relaxed) * uint64_t{1000};
    return replays == 0 ? longest : std::min(longest, elapsed_ns * (TRACE_MARKS / 2) / replays);
}

void ChipDrain::poll_control() {
    // Control and the marks are neighbors, so one read gets both.
    constexpr size_t from = offsetof(Control, composed);
    constexpr size_t size = STAGING_OFFSET + offsetof(Staging, marks) + sizeof(Staging::marks) - from;
    struct {
        alignas(8) std::array<std::byte, STAGING_OFFSET> control;
        std::array<TraceMark, TRACE_MARKS> marks;
    } copy;
    const uint64_t start = polled_at_ = now_ns();
    telemetry_.polls++;
    telemetry_.composed = 0;
    telemetry_.forced_pushes = 0;
    for (Core& core : cores_) {
        read_l1(core, copy.control.data() + from, size, control_address_ + from);
        Control control;
        std::memcpy(&control, copy.control.data(), sizeof(control));
        const auto extend = [](uint64_t known, uint32_t low) {
            return known + static_cast<int32_t>(low - static_cast<uint32_t>(known));
        };
        core.composed = extend(core.composed, control.composed);
        core.pushed = extend(core.pushed, control.pushed);
        core.last_end = static_cast<uint64_t>(control.last_end_hi & 0xFFFF) << 32 | control.last_end_lo;
        telemetry_.busy_cycles += static_cast<uint32_t>(control.busy_cycles - core.busy_cycles);
        core.busy_cycles = control.busy_cycles;
        core.replays = control.trace_replays;
        core.running = control.running;
        core.in_op = control.started == control.composed + 1;
        for (size_t i = 0; i < copy.marks.size(); i++) {
            const TraceMark& mark = copy.marks[i];
            // A replay that arrives during the read may leave a mark ahead of `composed`.
            core.marks[i] = {
                .composed = extend(core.composed, mark.composed),
                .begin = static_cast<uint64_t>(mark.begin_hi) << 32 | mark.begin_lo,
                .end = static_cast<uint64_t>(mark.end_hi) << 32 | mark.end_lo};
        }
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
    recorder_.sampler().set_period(
        index_, std::max(period_, recorder_.settings().replay_period.load(std::memory_order_relaxed)));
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

// The newest trace replay that has reached any core, or 0.
uint32_t ChipDrain::newest_mark() const {
    uint32_t newest = 0;
    for (const Core& core : cores_) {
        newest = std::max(newest, core.replays);
    }
    return newest;
}

// The oldest trace replay whose mark no core has overwritten.
uint32_t ChipDrain::oldest_mark() const {
    const uint32_t newest = newest_mark();
    return newest >= TRACE_MARKS ? newest - TRACE_MARKS + 1 : 1;
}

void ChipDrain::finish_replays(uint64_t now, bool closing) {
    const uint32_t started = started_replays();
    if (started != newest_replay_) {
        newest_replay_ = started;
        newest_since_ = now;
    }
    next_replay_ = std::max(next_replay_, oldest_mark());
    while (next_replay_ < started + (closing && started != 0 ? 1 : 0) && finish_replay(next_replay_, closing)) {
        next_replay_++;
    }
}

bool ChipDrain::finish_replay(uint32_t replay, bool closing) {
    const auto [trace, decision] = recorder_.sampler().decision(replay);
    ReplayRow row{.begin = std::numeric_limits<uint64_t>::max(), .trace = trace, .replay = replay, .opening = opening_};
    row.chip = static_cast<uint8_t>(chip_);
    std::vector<Range> ranges;
    bool arrived = true;
    for (const Core& core : cores_) {
        Range range{core.pushed, core.pushed};
        if (core.composed != 0) {
            // A replay ends where the next one starts.
            const Mark& mark = core.marks[replay % TRACE_MARKS];
            const Mark& next = core.marks[(replay + 1) % TRACE_MARKS];
            const bool is_last = core.replays == replay;
            range = {mark.composed, is_last ? core.composed : next.composed};
            row.begin = std::min(row.begin, mark.begin);
            if (range.end > range.begin) {
                row.end = std::max(row.end, is_last ? core.last_end : next.end);
            }
        }
        row.records += static_cast<uint32_t>(range.end - range.begin);
        arrived = arrived && range.end <= core.pushed;
        ranges.push_back(range);
    }
    const Usual& usual = usual_[trace];
    const uint64_t cycles = row.end - std::min(row.begin, row.end);
    const bool slow = usual.seen >= ReplaySampler::FIRST_REPLAYS && static_cast<double>(cycles) > usual.cycles * SLOW;
    const bool is_last = closing && replay == newest_replay_;
    ReadReason reason = decision;
    if (replay <= read_until_ || (is_last && reason == ReadReason::Skipped)) {
        reason = ReadReason::Idle;
    } else if (reason == ReadReason::Skipped && slow && slow_allowance_ > 0) {
        reason = ReadReason::Slow;
    }
    if (reason == ReadReason::First && allowance_ <= 0) {
        reason = ReadReason::Skipped;
    }
    if (reason != ReadReason::Skipped && !arrived && !closing) {
        return false;
    }
    // Reading a replay that the device overwrites meanwhile would also cost the next ones their time.
    const bool too_late = reason != ReadReason::Skipped && !closing && overtakes(ranges, cycles);
    if (reason == ReadReason::Slow) {
        slow_allowance_ -= static_cast<double>(row.records * sizeof(OpRecord));
    }
    bool whole = arrived;
    for (size_t i = 0; i < cores_.size(); i++) {
        const auto [begin, end] = ranges[i];
        if (reason == ReadReason::Skipped || too_late) {
            skip(cores_[i], end);
        } else if (begin != end) {
            whole = read(cores_[i], {std::max(begin, cores_[i].next), end}) && whole;
            whole = whole && cores_[i].read_from <= begin;
        }
    }
    row.read = static_cast<uint8_t>((whole && !too_late) || reason == ReadReason::Skipped ? reason : ReadReason::Lost);
    recorder_.replays.append(row);
    learn_usual(trace, static_cast<double>(cycles));
    return true;
}

// Whether the device would overwrite some of a replay's records before the link has carried all of them.
bool ChipDrain::overtakes(const std::vector<Range>& ranges, uint64_t cycles) const {
    if (copy_ns_ == 0 || cycles == 0) {
        return false;
    }
    uint64_t records = 0;
    double left = std::numeric_limits<double>::max();  // replays until the first record is gone
    for (size_t i = 0; i < cores_.size(); i++) {
        const uint64_t count = ranges[i].end - ranges[i].begin;
        if (count != 0) {
            records += count;
            const uint64_t since = cores_[i].composed - ranges[i].begin;
            const uint64_t room = ring_records_ - std::min<uint64_t>(ring_records_, since);
            left = std::min(left, static_cast<double>(room) / count);
        }
    }
    const double needed_ns =
        static_cast<double>(records * sizeof(OpRecord)) * copy_ns_ / copy_bytes_ + (now_ns() - polled_at_);
    return needed_ns > left * static_cast<double>(cycles) / CYCLES_PER_NS;
}

// Follows each trace's usual time in small steps, so one slow replay does not move it.
void ChipDrain::learn_usual(uint64_t trace, double cycles) {
    Usual& usual = usual_[trace];
    const double step = 0.1 * usual.cycles;
    usual.cycles = usual.seen == 0 ? cycles : usual.cycles + std::clamp(cycles - usual.cycles, -step, step);
    usual.seen++;
}

void ChipDrain::skip(Core& core, uint64_t until) {
    if (until > core.next) {
        telemetry_.skipped += until - core.next;
        core.next = core.read_from = until;
    }
}

void ChipDrain::read_tail(uint64_t now, bool closing) {
    uint64_t pending = 0;
    for (const Core& core : cores_) {
        pending += (core.pushed - core.next) * sizeof(OpRecord);
    }
    const bool idle = newest_replay_ == 0 || now - newest_since_ > TAIL_NS;
    double budget = allowance_;
    if (closing) {
        const double speed = copy_ns_ > 0 ? static_cast<double>(copy_bytes_) / copy_ns_ : 0.01;  // bytes per ns
        budget = speed * FINAL_READ_NS;
    } else if (next_replay_ < newest_replay_) {
        return;  // an earlier replay still waits for its records
    }
    if (pending == 0 || budget <= 0 || !(idle || closing)) {
        return;
    }
    // When the budget is too small, keep the newest records of every core.
    const uint64_t share = static_cast<double>(pending) <= budget
                               ? std::numeric_limits<uint64_t>::max()
                               : static_cast<uint64_t>(budget) / sizeof(OpRecord) / cores_.size();
    for (Core& core : cores_) {
        read_until_ = std::max(read_until_, core.replays);
        read(core, {std::max(core.next, core.pushed - std::min(core.pushed, share)), core.pushed});
    }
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

bool ChipDrain::read(Core& core, Range range) {
    // Reading a whole step from a remote chip takes many clock intervals.
    if (clock_->due()) {
        clock_->sample();
    }
    if (range.begin >= range.end) {
        return true;
    }
    skip(core, range.begin);
    core.next = range.end;
    // Keep a margin for records that the device writes during the read.
    const uint64_t kept = ring_records_ - ring_records_ / 16;
    const uint64_t oldest = core.composed - std::min(core.composed, kept);
    const bool whole = range.begin >= oldest;
    if (!whole) {
        const uint64_t first = std::min(oldest, range.end);
        telemetry_.lost += first - range.begin;
        range.begin = core.read_from = first;
    }
    const uint64_t start = now_ns();
    copy_from_dram(core, range);
    const auto all_valid = [&] {
        for (size_t i = 0; i < records_.size(); i++) {
            if (!valid(records_[i], range.begin + i)) {
                return false;
            }
        }
        return true;
    };
    uint64_t overwritten = 0;
    if (!all_valid()) {
        // Either the device overwrote records during the read, or `pushed` became visible before the posted writes
        // landed. One more read settles the second.
        uint32_t composed = 0;
        read_l1(core, &composed, sizeof(composed), control_address_ + offsetof(Control, composed));
        core.composed += static_cast<int32_t>(composed - static_cast<uint32_t>(core.composed));
        const uint64_t oldest_now = core.composed - std::min<uint64_t>(core.composed, ring_records_ - 1);
        overwritten = std::min(std::max(oldest_now, range.begin), range.end) - range.begin;
        if (overwritten == 0) {
            copy_from_dram(core, range);
        }
    }
    telemetry_.read_ns += now_ns() - start;
    allowance_ -= static_cast<double>(records_.size() * sizeof(OpRecord));

    rows_.clear();
    uint32_t replay = core.replays;
    for (size_t i = records_.size(); i-- > 0;) {
        if (!valid(records_[i], range.begin + i)) {
            continue;
        }
        // Records are in order, so counting back from the newest replay restores the number's high bits.
        replay -= static_cast<uint16_t>(replay - records_[i].trace_replay);
        rows_.push_back(
            {.index = range.begin + i,
             .replay = replay,
             .opening = opening_,
             .chip = static_cast<uint8_t>(chip_),
             .x = static_cast<uint8_t>(core.logical.x),
             .y = static_cast<uint8_t>(core.logical.y),
             .record = records_[i]});
    }
    std::reverse(rows_.begin(), rows_.end());
    recorder_.records.append(rows_);
    telemetry_.read += rows_.size();
    const uint64_t missing = records_.size() - rows_.size();
    telemetry_.lost += std::min(missing, overwritten);
    telemetry_.invalid += missing - std::min(missing, overwritten);
    return whole && rows_.size() == records_.size();
}

void ChipDrain::write_telemetry() {
    telemetry_.time_ns = now_ns();
    telemetry_.opening = opening_;
    telemetry_.chip = static_cast<uint32_t>(chip_);
    telemetry_.cores = cores_.size();
    recorder_.telemetry.append(telemetry_);
}

}  // namespace tt::tt_metal::flight_recorder
