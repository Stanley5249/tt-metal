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

    // The read of chip 0 in a recorded run, whose markers began at 8,121,196,865,986 cycles 70 s earlier.
    check("past 2^44", static_cast<double>(marker_cycles(5990, 4077531008)), 8138745589632.0);
    check("below 2^44", static_cast<double>(marker_cycles(0xFFF, 0xFFFFFFFF)), 17592186044415.0);

    if (failures == 0) {
        std::printf("clock anchor: all checks passed\n");
    }
    return failures == 0 ? 0 : 1;
}
