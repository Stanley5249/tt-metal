// SPDX-FileCopyrightText: © 2026 Tenstorrent AI ULC
//
// SPDX-License-Identifier: Apache-2.0

#include "impl/flight_recorder/chip_clock.hpp"

#include <algorithm>
#include <cmath>
#include <limits>

#include <tt-logger/tt-logger.hpp>
#include <tt-metalium/experimental/flight_recorder.hpp>

#include "hostdev/flight_recorder.h"
#include "llrt/tt_cluster.hpp"

namespace tt::tt_metal::flight_recorder {

using experimental::flight_recorder::now_ns;
using ::flight_recorder::Control;

namespace {

// The live halves of a Tensix wall clock, as seen over the NoC.
constexpr uint64_t CLOCK_LOW_ADDRESS = 0xFFB121F0;
constexpr uint64_t CLOCK_HIGH_ADDRESS = 0xFFB121F4;
constexpr double WRITE_NS = 200'000'000;
constexpr double LEARN_NS = 50'000'000;

}  // namespace

ChipClock::ChipClock(
    RingWriter& ring, const Cluster& cluster, const tt_cxy_pair& target, uint64_t control_address, bool remote) :
    ring_(ring), cluster_(cluster), target_(target), remote_(remote) {
    calibrate(control_address);
}

bool ChipClock::due() const { return now_ns() - last_.after > interval_ns(); }

uint32_t ChipClock::read_register(uint64_t address) const {
    uint32_t value = 0;
    cluster_.read_reg(&value, target_, address);
    return value;
}

// One read of the clock's low word. It wraps every four seconds, so the high word is read only to begin and
// after a long pause.
ChipClock::Anchor ChipClock::read() {
    Anchor best{.after = std::numeric_limits<uint64_t>::max()};
    uint32_t low = 0;
    for (int attempt = 0; attempt < (remote_ ? 1 : 2); attempt++) {
        const uint64_t before = now_ns();
        const uint32_t value = read_register(CLOCK_LOW_ADDRESS);
        const uint64_t after = now_ns();
        if (after - before < best.after - best.before) {
            best.before = before;
            best.after = after;
            low = value;
        }
    }
    if (last_.after == 0 || best.after - last_.after > 2'000'000'000) {
        uint32_t high = 0;
        do {
            high = read_register(CLOCK_HIGH_ADDRESS);
            best.before = now_ns();
            low = read_register(CLOCK_LOW_ADDRESS);
            best.after = now_ns();
        } while (read_register(CLOCK_HIGH_ADDRESS) != high);
        best.cycles = (static_cast<uint64_t>(high) << 32 | low) + offset_;
    } else {
        const auto last_low = static_cast<uint32_t>(last_.cycles - offset_);
        best.cycles = last_.cycles + static_cast<uint32_t>(low - last_low);
    }
    return best;
}

void ChipClock::write(Anchor& anchor) {
    if (!anchor.written) {
        anchor.written = true;
        ring_.write(bytes_of(ClockMessage{
            .header = {.size = sizeof(ClockMessage), .type = MessageType::Clock, .time_ns = anchor.after},
            .chip = static_cast<uint32_t>(target_.chip),
            .source = 0,
            .before_ns = anchor.before,
            .after_ns = anchor.after,
            .cycles = anchor.cycles}));
    }
}

void ChipClock::sample(bool last) {
    Anchor anchor = read();
    if (last_.after == 0) {
        write(anchor);
        base_ = reference_ = last_ = anchor;
        return;
    }
    const auto lost_ns = [&](const Anchor& from) {
        return anchor.ns() - from.ns() - static_cast<double>(anchor.cycles - from.cycles) * ns_per_cycle_;
    };
    const double noise = 1000 + static_cast<double>(anchor.after - anchor.before);
    const bool changed = ns_per_cycle_ == 0 || std::abs(lost_ns(base_)) > noise;
    slow_ = ns_per_cycle_ > 0 && lost_ns(last_) > noise;
    if (changed || last || anchor.ns() - base_.ns() > WRITE_NS) {
        if (changed) {
            write(last_);
        }
        write(anchor);
        base_ = anchor;
    }
    learn_rate(anchor);
    last_ = anchor;
}

// The usual rate is the fastest one seen lately. It follows a chip that settles at a lower clock only slowly.
void ChipClock::learn_rate(const Anchor& anchor) {
    const double elapsed = anchor.ns() - reference_.ns();
    if (elapsed < LEARN_NS || anchor.cycles == reference_.cycles) {
        return;
    }
    const double rate = elapsed / static_cast<double>(anchor.cycles - reference_.cycles);
    ns_per_cycle_ = ns_per_cycle_ == 0 ? rate : std::min(rate, ns_per_cycle_ * 1.0005);
    reference_ = anchor;
}

// Cores stamp records with their own wall clock, and the host samples a chip's clock through a register read.
// On a remote chip the two differ by a constant. Firmware answers each ping with its own stamp, which must lie
// between a register read before the ping and one after the answer. Intersecting many such brackets bounds the
// constant better than one round trip, and it needs neither the host clock nor the clock rate. Low words are
// enough, because the constant is far below their wrap of about four seconds.
void ChipClock::calibrate(uint64_t control_address) {
    int64_t low = std::numeric_limits<int64_t>::min();
    int64_t high = std::numeric_limits<int64_t>::max();
    for (uint32_t ping = 1; ping <= 256; ping++) {
        Control control{};
        control.ping = ping;
        const uint32_t before = read_register(CLOCK_LOW_ADDRESS);
        cluster_.write_core(&control.ping, sizeof(control.ping), target_, control_address + offsetof(Control, ping));
        const uint64_t deadline = now_ns() + 10'000'000;
        do {
            cluster_.read_core(&control.pong, sizeof(control.pong), target_, control_address + offsetof(Control, pong));
        } while (control.pong != ping && now_ns() < deadline);
        const uint32_t after = read_register(CLOCK_LOW_ADDRESS);
        cluster_.read_core(
            &control.pong_lo, sizeof(control.pong_lo), target_, control_address + offsetof(Control, pong_lo));
        if (control.pong != ping) {
            break;
        }
        low = std::max<int64_t>(low, static_cast<int32_t>(control.pong_lo - after));
        high = std::min<int64_t>(high, static_cast<int32_t>(control.pong_lo - before));
    }
    if (low == std::numeric_limits<int64_t>::min()) {
        log_warning(tt::LogMetal, "Flight recorder: chip {} did not answer a clock ping", target_.chip);
        offset_error_ = std::numeric_limits<int64_t>::max();
        return;
    }
    // A bracket that contains zero means that both reads are the same counter.
    offset_ = low <= 0 && high >= 0 ? 0 : low + ((high - low) / 2);
    offset_error_ = (high - low) / 2;
    log_info(
        tt::LogMetal,
        "Flight recorder chip {}: core clock minus register clock in [{}, {}] cycles",
        target_.chip,
        low,
        high);
}

}  // namespace tt::tt_metal::flight_recorder
