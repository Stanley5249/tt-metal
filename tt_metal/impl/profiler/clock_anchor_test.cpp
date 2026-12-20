// Host test of the clock anchors that place device markers on host time in Tracy. fork/tests/test_host.py runs it.

#include <cmath>
#include <cstdint>
#include <cstdio>
#include <vector>

#include "clock_anchor.hpp"

namespace {

using tt::tt_metal::ClockAnchor;

int failures = 0;

void check(const char* name, double value, double expected) {
    if (std::fabs(value - expected) > 1e-6) {
        std::printf("FAIL %s: %f, want %f\n", name, value, expected);
        failures++;
    }
}

}  // namespace

int main() {
    using tt::tt_metal::cycles_to_host_time;
    using tt::tt_metal::marker_cycles;

    // 2 host units per cycle at mesh open, then a chip that slowed to 10, then full speed again.
    const std::vector<ClockAnchor> anchors = {{1000, 100}, {2000, 200}, {3000, 700}};
    check("before", cycles_to_host_time(anchors, 90, 2.0), 980);
    check("first", cycles_to_host_time(anchors, 100, 2.0), 1000);
    check("slow part", cycles_to_host_time(anchors, 150, 2.0), 1500);
    check("middle", cycles_to_host_time(anchors, 200, 2.0), 2000);
    check("fast part", cycles_to_host_time(anchors, 450, 2.0), 2500);
    check("last", cycles_to_host_time(anchors, 700, 2.0), 3000);
    check("after", cycles_to_host_time(anchors, 710, 2.0), 3020);

    const std::vector<ClockAnchor> one = {{42, 7}};
    check("one anchor, before it", cycles_to_host_time(one, 3, 2.0), 34);
    check("one anchor, after it", cycles_to_host_time(one, 10, 2.0), 48);

    // Markers carry 12 of the 32 high bits. The first is from chip 0 in a recorded run, 70 s older than its clock read.
    const auto cycles = [](uint32_t high, uint32_t low, uint32_t clock_high) {
        return static_cast<double>(marker_cycles(high, low, clock_high));
    };
    check("past 2^44", cycles(0x762, 4077531008, 0x1766), 5986.0 * 4294967296 + 4077531008);
    check("same high half", cycles(0xFFF, 7, 0xFFF), 4095.0 * 4294967296 + 7);
    check("clock not read", cycles(0x762, 5, 0), 1890.0 * 4294967296 + 5);

    // A zone that starts 10 cycles before 2^44 and ends 10 after it, between two anchors at 1 host unit per cycle.
    constexpr uint64_t WRAP = uint64_t{1} << 44;
    const std::vector<ClockAnchor> wrap = {{1000, WRAP - 100}, {1200, WRAP + 100}};
    const uint64_t start = marker_cycles(0xFFF, 0xFFFFFFF6, 0x1000);
    const uint64_t end = marker_cycles(0, 10, 0x1000);
    check("zone across 2^44", static_cast<double>(end) - static_cast<double>(start), 20);
    check("start across 2^44", cycles_to_host_time(wrap, start, 1.0), 1090);
    check("end across 2^44", cycles_to_host_time(wrap, end, 1.0), 1110);
    check("decoded before the wrap", static_cast<double>(marker_cycles(0xFFF, 0xFFFFFFF6, 0xFFF)), WRAP - 10.0);

    if (failures == 0) {
        std::printf("clock anchor: all checks passed\n");
    }
    return failures == 0 ? 0 : 1;
}
