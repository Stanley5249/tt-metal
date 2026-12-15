// Host test of ReplaySampler, which decides the trace replays that the flight recorder reads when it cannot read
// all of them. fork/tests/test_host.py runs it.

#include <cstdio>
#include <set>
#include <string>
#include <vector>

#include "impl/flight_recorder/sampler.cpp"

namespace {

using tt::tt_metal::flight_recorder::ReadReason;
using tt::tt_metal::flight_recorder::ReplaySampler;

int failures = 0;

void check(const std::string& name, bool passed) {
    std::printf("%s %s\n", passed ? "ok  " : "FAIL", name.c_str());
    failures += passed ? 0 : 1;
}

// Submits `steps` rounds of `traces` and returns the rounds in which each trace was sampled.
std::vector<std::set<uint32_t>> sampled_rounds(uint32_t period, uint32_t steps, uint32_t traces) {
    ReplaySampler sampler;
    sampler.reset(2);
    sampler.set_period(1, period);
    std::vector<std::set<uint32_t>> rounds(traces);
    for (uint32_t step = 0; step < steps; step++) {
        for (uint32_t trace = 0; trace < traces; trace++) {
            if (sampler.decision(static_cast<uint32_t>(sampler.submit(trace))).reason != ReadReason::Skipped) {
                rounds[trace].insert(step);
            }
        }
    }
    return rounds;
}

void period_one_samples_everything() {
    check("period one samples every replay", sampled_rounds(1, 100, 2)[1].size() == 100);
}

void period_spaces_the_samples() {
    const auto rounds = sampled_rounds(8, 800, 1)[0];
    // One per block of eight, and the first sixteen replays in any case.
    check("one sample per period", rounds.size() >= 98 + 16 && rounds.size() <= 100 + 16);
}

void first_replays_are_always_sampled() {
    const auto rounds = sampled_rounds(1024, 4, 3);
    bool passed = true;
    for (const auto& trace : rounds) {
        passed = passed && trace.size() == 4;
    }
    check("a trace's first replays are sampled at any period", passed);
}

void traces_of_one_step_are_sampled_together() {
    const auto rounds = sampled_rounds(16, 500, 4);
    check("traces that follow each other are sampled in the same steps", rounds[0] == rounds[3]);
}

void a_rare_trace_is_not_hidden() {
    ReplaySampler sampler;
    sampler.reset(1);
    sampler.set_period(0, 8);
    uint32_t rare = 0;
    for (uint32_t i = 0; i < 8 * 80; i++) {
        // Trace 1 always falls on the same place of the overall order.
        const bool is_rare = i % 8 == 3;
        const auto decision = sampler.decision(static_cast<uint32_t>(sampler.submit(is_rare ? 1 : 0)));
        rare += decision.trace == 1 && decision.reason == ReadReason::Sampled ? 1 : 0;
    }
    check("a trace replayed once per period is sampled once per period of its own", rare == 10);
}

void the_slowest_chip_sets_the_period() {
    ReplaySampler sampler;
    sampler.reset(2);
    sampler.set_period(0, 4);
    sampler.set_period(1, 32);
    sampler.set_period(0, 2);
    check("the slowest chip sets the period", sampler.period() == 32);
    sampler.set_period(1, 1);
    check("the period shrinks when the slowest chip catches up", sampler.period() == 2);
}

void replays_are_numbered_from_one_after_a_reset() {
    ReplaySampler sampler;
    sampler.reset(1);
    sampler.submit(7);
    sampler.reset(1);
    check("replays are numbered from one, as on the device", sampler.submit(7) == 1 && sampler.submit(7) == 2);
}

}  // namespace

int main() {
    period_one_samples_everything();
    period_spaces_the_samples();
    first_replays_are_always_sampled();
    traces_of_one_step_are_sampled_together();
    a_rare_trace_is_not_hidden();
    the_slowest_chip_sets_the_period();
    replays_are_numbered_from_one_after_a_reset();
    return failures == 0 ? 0 : 1;
}
