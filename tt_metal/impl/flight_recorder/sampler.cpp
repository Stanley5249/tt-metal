// SPDX-FileCopyrightText: © 2026 Tenstorrent AI ULC
//
// SPDX-License-Identifier: Apache-2.0

#include "impl/flight_recorder/sampler.hpp"

#include <algorithm>
#include <array>
#include <bit>
#include <chrono>
#include <cstddef>
#include <cstdlib>
#include <cstring>
#include <string_view>
#include <thread>

#include <fmt/format.h>
#include <tt-logger/tt-logger.hpp>
#include <tt-metalium/host_api.hpp>
#include <tt-metalium/kernel_types.hpp>
#include <tt_stl/assert.hpp>
#include <tt-umd/soc_descriptor.hpp>

#include "device/device_impl.hpp"
#include "impl/context/metal_context.hpp"
#include "impl/context/metal_env_impl.hpp"
#include "impl/dispatch/dispatch_core_manager.hpp"
#include "impl/flight_recorder/stream.hpp"
#include "impl/kernels/kernel.hpp"
#include "impl/program/program_impl.hpp"
#include "impl/program/slow_dispatch.hpp"
#include "llrt/hal.hpp"
#include "llrt/tt_cluster.hpp"

namespace tt::tt_metal::flight_recorder {

using ::flight_recorder::SAMPLE_NOC_BIT;
using ::flight_recorder::SAMPLE_PAGES;
using ::flight_recorder::SAMPLE_VALUES;
using ::flight_recorder::SAMPLE_WORDS;
using ::flight_recorder::SampleBlock;
using ::flight_recorder::SamplerControl;
using ::flight_recorder::SamplerMemory;
using ::flight_recorder::SampleTarget;

namespace {

constexpr auto STOP_PATIENCE = std::chrono::milliseconds(500);

// Wormhole registers, all read over NoC 0 unless a comment says otherwise. Each tile has one NoC interface (NIU) per
// NoC, and each NIU counts 32-byte words since reset.
constexpr std::array<uint64_t, 2> NIU{0xFFB20000, 0xFFB30000};  // of Tensix and Ethernet tiles
constexpr uint64_t OWN_NIU = 0xFFFB20000;  // of PCIe and ARC tiles, for the NoC that carries the read
// The three tiles of a DRAM channel answer for all of their NIUs at this address.
constexpr uint64_t DRAM_NIU = 0x100080000;
constexpr uint64_t DRAM_NIU_STRIDE = 0x8000;
constexpr uint64_t COUNTERS = 0x200;  // noc_parameters.h numbers them
constexpr uint64_t ROUTER_Y = 0x308;  // not documented, found by comparing known copies with an idle chip
constexpr uint64_t ROUTER_X = 0x310;
constexpr uint64_t DEBUG_SELECT = 0xFFB12054;
constexpr uint64_t DEBUG_VALUE = 0xFFB1205C;

struct Counter {
    const char* name;
    uint32_t index;
};
constexpr std::array SERVED{
    Counter{"read", 0x33},           // words sent to readers
    Counter{"write", 0x38},          // words received
    Counter{"write_posted", 0x39}};  // words received that need no answer
constexpr std::array INITIATED{
    Counter{"out_read", 0x03},           // words received for this tile's own reads
    Counter{"out_write", 0x08},          // words that this tile wrote elsewhere
    Counter{"out_write_posted", 0x09}};  // the same, without an answer

struct Risc {
    const char* name;
    uint32_t select;  // the debug bus signal that shows its program counter
};
constexpr std::array RISCS{
    Risc{"pc.brisc", 10}, Risc{"pc.ncrisc", 24}, Risc{"pc.trisc0", 12}, Risc{"pc.trisc1", 14}, Risc{"pc.trisc2", 16}};

std::vector<std::string> split(std::string_view text) {
    std::vector<std::string> parts;
    while (!text.empty()) {
        const size_t comma = std::min(text.find(','), text.size());
        if (comma > 0) {
            parts.emplace_back(text.substr(0, comma));
        }
        text.remove_prefix(std::min(comma + 1, text.size()));
    }
    return parts;
}

const std::vector<std::string>& names() {
    static const std::vector<std::string> value = [] {
        const char* text = std::getenv("TT_METAL_FLIGHT_RECORDER_SAMPLE");
        return split(text != nullptr ? text : "");
    }();
    return value;
}

uint32_t period_ns() {
    const char* text = std::getenv("TT_METAL_FLIGHT_RECORDER_SAMPLE_NS");
    return text != nullptr && *text != '\0' ? static_cast<uint32_t>(std::strtoul(text, nullptr, 10)) : 10'000;
}

// Cuts a list into pages that samplers may share out among themselves. Neighbors in a list should be on different
// tiles, because a tile answers one register read after another and the reads behind them wait.
void add_pages(std::vector<ProbeGroup>& groups, const std::vector<Probe>& probes, size_t size = SAMPLE_VALUES) {
    for (size_t begin = 0; begin < probes.size(); begin += size) {
        const auto first = probes.begin() + begin;
        groups.push_back({ProbePage{.probes = {first, first + std::min(size, probes.size() - begin)}}});
    }
}

}  // namespace

SampleTarget sample_target(const CoreCoord& tile, uint64_t address, uint32_t noc) {
    constexpr uint32_t X_SHIFT = 4;  // an address has 36 bits, and a coordinate 6
    constexpr uint32_t Y_SHIFT = 10;
    return {
        .low = static_cast<uint32_t>(address),
        .high = static_cast<uint32_t>(address >> 32) | static_cast<uint32_t>(tile.x) << X_SHIFT |
                static_cast<uint32_t>(tile.y) << Y_SHIFT | (noc != 0 ? SAMPLE_NOC_BIT : 0)};
}

bool is_sampling() { return level() != 0 && !names().empty(); }

bool is_sampled(std::string_view name) { return level() != 0 && std::ranges::find(names(), name) != names().end(); }

std::vector<ProbeGroup> Samplers::groups(Device& device, const std::vector<CoreCoord>& loaders) const {
    const metal_SocDescriptor& soc = cluster_.get_soc_desc(chip_);
    const auto tiles = [&](CoreType type) { return soc.get_cores(type, CoordSystem::NOC0); };
    const CoreCoord grid = soc.grid_size;
    const CoreCoord worker_grid = device.logical_grid_size();
    const auto for_workers = [&](const auto& visit) {
        for (uint32_t y = 0; y < worker_grid.y; y++) {
            for (uint32_t x = 0; x < worker_grid.x; x++) {
                const CoreCoord logical{x, y};
                const CoreCoord tile = soc.get_physical_tensix_core_from_logical(logical);
                visit(Probe{.tile = tile, .worker = logical, .is_worker = true}, logical);
            }
        }
    };
    // The address of a DRAM tile's NIU in the window that its whole channel shares.
    const auto dram_niu = [](const CoreCoord& tile, uint32_t noc) {
        constexpr std::array<uint32_t, 3> PLACE{2, 0, 1};  // of the rows that are 0, 1 and 2 modulo 3
        return DRAM_NIU + (PLACE[tile.y % PLACE.size()] * 2 + noc) * DRAM_NIU_STRIDE;
    };

    // The bank that kernels reach through a tile, or -1.
    const auto bank_of = [&](const CoreCoord& tile, uint8_t noc) {
        for (int view = 0; view < static_cast<int>(soc.get_num_dram_views()); view++) {
            if (soc.get_preferred_worker_core_for_dram_view(view, noc) == tile) {
                return view;
            }
        }
        return -1;
    };

    // A register read keeps a DRAM tile from serving data for about 100 cycles, which cost Gemma 4 a tenth of its
    // speed. Every channel has a tile that serves no bank on a NoC, so that one answers for all three.
    const auto dram = tiles(CoreType::DRAM);
    const auto channel = [&](const CoreCoord& tile) {
        return soc.translate_coord_to({tile, CoreType::DRAM, CoordSystem::NOC0}, CoordSystem::LOGICAL).x;
    };
    const auto quiet = [&](const CoreCoord& tile, uint8_t noc) {
        for (const auto& core : dram) {
            const CoreCoord other{core.x, core.y};
            if (channel(other) == channel(tile) && bank_of(other, noc) < 0) {
                return other;
            }
        }
        return tile;
    };

    std::vector<ProbeGroup> result;
    for (const std::string& name : names()) {
        std::vector<Probe> probes;
        if (name == "dram") {
            for (const Counter& counter : SERVED) {
                for (uint8_t noc = 0; noc < NIU.size(); noc++) {
                    for (const auto& core : dram) {
                        const CoreCoord tile{core.x, core.y};
                        const Probe probe{
                            .metric = fmt::format("dram.{}", counter.name),
                            .target = sample_target(quiet(tile, 0), dram_niu(tile, noc) + COUNTERS + counter.index * 4),
                            .noc = noc,
                            .tile = tile,
                            .bank = bank_of(tile, noc)};
                        probes.push_back(probe);
                    }
                }
            }
            add_pages(result, probes, NIU.size() * dram.size());
        } else if (name == "pcie") {
            for (const auto& tile : tiles(CoreType::PCIE)) {
                for (uint8_t noc = 0; noc < NIU.size(); noc++) {
                    const CoreCoord at =
                        noc == 0 ? CoreCoord{tile.x, tile.y} : CoreCoord{grid.x - 1 - tile.x, grid.y - 1 - tile.y};
                    const auto add = [&](const Counter& counter) {
                        probes.push_back(
                            {.metric = fmt::format("pcie.{}", counter.name),
                             .target = sample_target(at, OWN_NIU + COUNTERS + counter.index * 4, noc),
                             .noc = noc,
                             .tile = {tile.x, tile.y}});
                    };
                    std::ranges::for_each(SERVED, add);
                    std::ranges::for_each(INITIATED, add);
                }
            }
            add_pages(result, probes);
        } else if (name == "core") {
            for (uint8_t noc = 0; noc < NIU.size(); noc++) {
                const auto add = [&](const Counter& counter) {
                    for_workers([&](Probe probe, const CoreCoord& logical) {
                        probe.metric = fmt::format("core.{}", counter.name);
                        probe.target = sample_target(
                            device.virtual_core_from_logical_core(logical, CoreType::WORKER),
                            NIU[noc] + COUNTERS + counter.index * 4);
                        probe.noc = noc;
                        probes.push_back(probe);
                    });
                };
                std::ranges::for_each(SERVED, add);
                std::ranges::for_each(INITIATED, add);
            }
            add_pages(result, probes);
        } else if (name == "load") {
            for (uint8_t noc = 0; noc < NIU.size(); noc++) {
                for (const CoreCoord& logical : loaders) {
                    probes.push_back(
                        {.metric = "load.out_read",
                         .target = sample_target(
                             device.virtual_core_from_logical_core(logical, CoreType::ETH),
                             NIU[noc] + COUNTERS + INITIATED[0].index * 4),
                         .noc = noc,
                         .tile = soc.get_physical_ethernet_core_from_logical(logical),
                         .channel = static_cast<int>(logical.y)});
                }
            }
            add_pages(result, probes);
        } else if (name == "eth") {
            for (const CoreCoord& logical : device.get_active_ethernet_cores()) {
                const CoreCoord tile = soc.get_physical_ethernet_core_from_logical(logical);
                const CoreCoord virtual_core = device.virtual_core_from_logical_core(logical, CoreType::ETH);
                constexpr std::array REGISTERS{
                    std::pair{"eth.sent", 0xFFB90040u},
                    std::pair{"eth.resent", 0xFFB90068u},
                    std::pair{"eth.received", 0xFFB92014u},
                    std::pair{"eth.dropped", 0xFFB9204Cu}};
                constexpr uint32_t QUEUE_STRIDE = 0x1000;
                for (uint32_t queue = 0; queue < 2; queue++) {
                    for (const auto& [metric, address] : REGISTERS) {
                        probes.push_back(
                            {.metric = fmt::format("{}{}", metric, queue),
                             .target = sample_target(virtual_core, address + queue * QUEUE_STRIDE),
                             .tile = tile,
                             .channel = static_cast<int>(logical.y)});
                    }
                }
            }
            add_pages(result, probes);
        } else if (name == "noc") {
            // A request is still on its way when the next one samples a router, so the routers of one NoC are read over
            // the other. PCIe and ARC tiles show only the NoC that carries the read.
            const auto add =
                [&](const CoreCoord& tile, const CoreCoord& through, uint64_t niu, uint8_t noc, uint8_t carrier) {
                    const CoreCoord at =
                        carrier == 0 ? through : CoreCoord{grid.x - 1 - through.x, grid.y - 1 - through.y};
                    probes.push_back(
                        {.metric = "noc.x", .target = sample_target(at, niu + ROUTER_X, carrier), .noc = noc, .tile = tile});
                };
            std::vector<tt::umd::CoreCoord> tensix = tiles(CoreType::TENSIX);
            std::ranges::copy(soc.get_harvested_cores(CoreType::TENSIX, CoordSystem::NOC0), std::back_inserter(tensix));
            std::ranges::copy(tiles(CoreType::ETH), std::back_inserter(tensix));
            for (uint8_t noc = 0; noc < NIU.size(); noc++) {
                const uint8_t other = 1 - noc;
                for (const auto& core : tensix) {
                    add({core.x, core.y}, {core.x, core.y}, NIU[noc], noc, other);
                }
                for (const auto& core : dram) {
                    const CoreCoord tile{core.x, core.y};
                    add(tile, quiet(tile, other), dram_niu(tile, noc), noc, other);
                }
                for (const CoreType type : {CoreType::PCIE, CoreType::ARC}) {
                    for (const auto& core : tiles(type)) {
                        add({core.x, core.y}, {core.x, core.y}, OWN_NIU, noc, noc);
                    }
                }
            }
            const size_t count = probes.size();
            for (size_t i = 0; i < count; i++) {
                Probe probe = probes[i];
                probe.metric = "noc.y";
                probe.target.low += ROUTER_Y - ROUTER_X;
                probes.push_back(probe);
            }
            add_pages(result, probes);
        } else if (name == "pc") {
            ProbeGroup group;
            const CoreCoord first = device.virtual_core_from_logical_core({0, 0}, CoreType::WORKER);
            const CoreCoord last =
                device.virtual_core_from_logical_core({worker_grid.x - 1, worker_grid.y - 1}, CoreType::WORKER);
            TT_FATAL(
                last.x - first.x + 1 == worker_grid.x && last.y - first.y + 1 == worker_grid.y &&
                    worker_grid.x * worker_grid.y <= SAMPLE_VALUES,
                "The flight recorder can sample program counters only of a grid of up to {} cores",
                SAMPLE_VALUES);
            for (const Risc& risc : RISCS) {
                ProbePage& page = group.emplace_back();
                const SampleTarget end = sample_target(last, DEBUG_SELECT);
                constexpr uint32_t START_X_SHIFT = 16;  // a multicast address holds the first corner above the last
                constexpr uint32_t START_Y_SHIFT = 22;
                page.select = {
                    .low = end.low,
                    .high = end.high | static_cast<uint32_t>(first.x) << START_X_SHIFT |
                            static_cast<uint32_t>(first.y) << START_Y_SHIFT,
                    .value = 1u << 29 | 7u << 16 | risc.select,
                    .cores = static_cast<uint32_t>(worker_grid.x * worker_grid.y)};
                for_workers([&](Probe probe, const CoreCoord& logical) {
                    probe.metric = risc.name;
                    probe.target =
                        sample_target(device.virtual_core_from_logical_core(logical, CoreType::WORKER), DEBUG_VALUE);
                    page.probes.push_back(probe);
                });
            }
            result.push_back(std::move(group));
        } else {
            TT_THROW("TT_METAL_FLIGHT_RECORDER_SAMPLE knows dram, pcie, core, eth, noc, pc and load, not {}", name);
        }
    }
    return result;
}

std::vector<CoreCoord> idle_ethernet_cores(Device& device) {
    std::unordered_set<CoreCoord> idle = device.get_inactive_ethernet_cores();
    auto& dispatch = MetalContext::instance().get_dispatch_core_manager();
    if (dispatch.get_dispatch_core_type() == CoreType::ETH) {
        for (const CoreCoord& core : dispatch.get_all_logical_dispatch_cores(device.id())) {
            idle.erase(core);
        }
    }
    std::vector<CoreCoord> cores(idle.begin(), idle.end());
    std::ranges::sort(cores, {}, [](const CoreCoord& core) { return std::pair(core.y, core.x); });
    return cores;
}

Samplers::Samplers(
    Recorder& recorder,
    MetalEnvImpl& env,
    Device& device,
    uint8_t opening,
    const std::vector<CoreCoord>& cores,
    const std::vector<CoreCoord>& loaders,
    uint64_t region_end) :
    recorder_(recorder),
    cluster_(env.get_cluster()),
    chip_(device.id()),
    opening_(opening),
    ring_address_(region_end - SAMPLE_RING_BYTES),
    ring_blocks_(SAMPLE_RING_BYTES / sizeof(SampleBlock)) {
    TT_FATAL(cluster_.arch() == tt::ARCH::WORMHOLE_B0, "The flight recorder samples registers only on Wormhole");
    const auto& hal = env.get_hal();
    memory_ = hal.get_dev_addr(HalProgrammableCoreType::IDLE_ETH, HalL1MemAddrType::UNRESERVED);
    memory_ = (memory_ + 31) / 32 * 32;
    const size_t most = std::min<size_t>(cores.size(), device.num_dram_channels());

    // Give each group to the sampler with the shortest list, the longest groups first.
    std::vector<ProbeGroup> all = groups(device, loaders);
    std::ranges::stable_sort(all, std::greater{}, &ProbeGroup::size);
    std::vector<ProbeGroup> lists(std::min(most, all.size()));
    TT_FATAL(!lists.empty(), "The flight recorder found no idle Ethernet core on chip {} to sample from", chip_);
    for (ProbeGroup& group : all) {
        ProbeGroup& list = *std::ranges::min_element(lists, {}, &ProbeGroup::size);
        std::ranges::move(group, std::back_inserter(list));
    }
    const uint64_t period = uint64_t{period_ns()} * cluster_.get_device_aiclk(chip_) / 1000;
    for (size_t i = 0; i < lists.size(); i++) {
        TT_FATAL(
            lists[i].size() <= SAMPLE_PAGES,
            "Chip {} has only {} idle Ethernet cores, too few for TT_METAL_FLIGHT_RECORDER_SAMPLE",
            chip_,
            most);
        launch(device, cores[i], lists[i], static_cast<uint32_t>(period));
        define(i, lists[i], static_cast<uint32_t>(period));
    }
}

void Samplers::launch(Device& device, const CoreCoord& core, const ProbeGroup& pages, uint32_t period) {
    Sampler& sampler = samplers_.emplace_back();
    sampler.logical = core;
    sampler.virtual_core = device.virtual_core_from_logical_core(core, CoreType::ETH);
    sampler.bank = static_cast<uint32_t>(samplers_.size() - 1);

    const metal_SocDescriptor& soc = cluster_.get_soc_desc(chip_);
    const SampleTarget ring = sample_target(
        soc.get_preferred_worker_core_for_dram_view(static_cast<int>(sampler.bank), 0),
        ring_address_ + soc.get_address_offset(static_cast<int>(sampler.bank)));
    auto control = std::make_unique<SamplerControl>();
    control->period = period;
    control->pages = static_cast<uint32_t>(pages.size());
    control->ring_low = ring.low;
    control->ring_high = ring.high;
    control->ring_blocks = ring_blocks_;
    const CoreCoord worker = device.virtual_core_from_logical_core({0, 0}, CoreType::WORKER);
    control->worker_clock[0] = sample_target(worker, CLOCK_LOW_ADDRESS);
    control->worker_clock[1] = sample_target(worker, CLOCK_HIGH_ADDRESS);
    for (size_t page = 0; page < pages.size(); page++) {
        control->counts[page] = static_cast<uint32_t>(pages[page].probes.size());
        sampler.counts.push_back(control->counts[page]);
        control->selects[page] = pages[page].select;
        std::ranges::transform(pages[page].probes, control->targets[page], &Probe::target);
    }
    cluster_.write_core(control.get(), sizeof(SamplerControl), tt_cxy_pair(chip_, sampler.virtual_core), memory_);
    cluster_.l1_barrier(chip_);

    sampler.program = std::make_unique<Program>(CreateProgram());
    CreateKernel(
        *sampler.program,
        "tt_metal/impl/flight_recorder/kernels/sampler.cpp",
        core,
        EthernetConfig{
            .eth_mode = Eth::IDLE,
            .noc = NOC::NOC_0,
            .processor = DataMovementProcessor::RISCV_0,
            .named_compile_args = {{"memory", static_cast<uint32_t>(memory_)}}});
    sampler.program->impl().compile(&device, /*force_slow_dispatch=*/true);
    slow_dispatch::LaunchProgramAsync(device, *sampler.program, /*force_slow_dispatch=*/true);
}

void Samplers::define(size_t sampler, const ProbeGroup& pages, uint32_t period) const {
    recorder_.define(fmt::format(
        R"({{"kind":"sampler","opening":{},"chip":{},"sampler":{},"channel":{},"pages":{},"period":{}}})",
        opening_,
        chip_,
        sampler,
        samplers_[sampler].logical.y,
        pages.size(),
        period));
    for (size_t page = 0; page < pages.size(); page++) {
        for (size_t slot = 0; slot < pages[page].probes.size(); slot++) {
            const Probe& probe = pages[page].probes[slot];
            std::string line = fmt::format(
                R"({{"kind":"probe","opening":{},"chip":{},"sampler":{},"page":{},"slot":{},"metric":"{}","noc":{},"x":{},"y":{})",
                opening_,
                chip_,
                sampler,
                page,
                slot,
                probe.metric,
                probe.noc,
                probe.tile.x,
                probe.tile.y);
            if (probe.bank >= 0) {
                line += fmt::format(R"(,"bank":{})", probe.bank);
            }
            if (probe.channel >= 0) {
                line += fmt::format(R"(,"channel":{})", probe.channel);
            }
            if (probe.is_worker) {
                line += fmt::format(R"(,"core_x":{},"core_y":{})", probe.worker.x, probe.worker.y);
            }
            recorder_.define(line + "}");
        }
    }
}

Samplers::~Samplers() {
    const auto address = [&](size_t field) { return memory_ + field; };
    for (const Sampler& sampler : samplers_) {
        const uint32_t stop = 1;
        cluster_.write_core(
            &stop, sizeof(stop), tt_cxy_pair(chip_, sampler.virtual_core), address(offsetof(SamplerControl, stop)));
    }
    const auto deadline = std::chrono::steady_clock::now() + STOP_PATIENCE;
    for (const Sampler& sampler : samplers_) {
        uint32_t done = 0;
        while (done == 0) {
            cluster_.read_core(
                &done, sizeof(done), tt_cxy_pair(chip_, sampler.virtual_core), address(offsetof(SamplerControl, done)));
            if (done == 0 && std::chrono::steady_clock::now() > deadline) {
                log_warning(tt::LogMetal, "Flight recorder: a sampler on chip {} did not stop", chip_);
                break;
            }
        }
    }
}

void Samplers::keep_alive() {
    alive_++;
    for (const Sampler& sampler : samplers_) {
        cluster_.write_core(
            &alive_,
            sizeof(alive_),
            tt_cxy_pair(chip_, sampler.virtual_core),
            memory_ + offsetof(SamplerControl, alive));
    }
}

void Samplers::poll() {
    for (Sampler& sampler : samplers_) {
        uint32_t blocks = 0;
        cluster_.read_core(
            &blocks,
            sizeof(blocks),
            tt_cxy_pair(chip_, sampler.virtual_core),
            memory_ + offsetof(SamplerControl, blocks));
        sampler.written += static_cast<int32_t>(blocks - static_cast<uint32_t>(sampler.written));
    }
}

void Samplers::open_segment() {
    for (Sampler& sampler : samplers_) {
        sampler.cursor.open(sampler.written);
    }
}

std::vector<Samplers::Range> Samplers::newest(double part, uint32_t& lost) {
    std::vector<Range> ranges;
    const auto most = static_cast<uint64_t>(ring_blocks_ * part);
    for (size_t i = 0; i < samplers_.size(); i++) {
        Sampler& sampler = samplers_[i];
        const uint64_t begin = std::max(sampler.cursor.end, sampler.written - std::min(sampler.written, most));
        if (begin != sampler.cursor.end) {
            lost += begin - sampler.cursor.end;
            sampler.cursor.open(begin);
        }
        sampler.cursor.end = sampler.written;
        ranges.push_back({i, begin, sampler.written});
    }
    return ranges;
}

std::vector<Samplers::Range> Samplers::between(uint64_t begin, uint64_t end, uint32_t& lost) {
    std::vector<Range> ranges;
    for (size_t i = 0; i < samplers_.size(); i++) {
        Sampler& sampler = samplers_[i];
        if (sampler.written == 0) {
            continue;
        }
        // The last block that starts before a moment, or the oldest one that the ring will still hold in a while.
        const uint64_t oldest = sampler.written - std::min<uint64_t>(sampler.written, ring_blocks_ * 9 / 10);
        const auto last_before = [&](uint64_t moment) {
            uint64_t low = oldest;
            uint64_t high = sampler.written;
            while (high - low > 1) {
                const uint64_t middle = low + (high - low) / 2;
                (start_of(i, middle) <= moment ? low : high) = middle;
            }
            return low;
        };
        const uint64_t first = last_before(begin);
        lost += first == oldest && oldest != 0 && start_of(i, first) > begin;  // at least one
        for (const auto& [from, to] : sampler.cursor.claim(first, last_before(end) + 1)) {
            ranges.push_back({i, from, to});
        }
    }
    return ranges;
}

uint64_t Samplers::start_of(size_t sampler, uint64_t block) const {
    std::array<uint32_t, offsetof(SampleBlock, data) / sizeof(uint32_t)> words{};
    const Place at = place(sampler, block);
    cluster_.read_dram_vec(words.data(), sizeof(words), chip_, at.bank, at.address);
    constexpr size_t LOW = offsetof(SampleBlock, worker_lo) / sizeof(uint32_t);
    return words[0] == static_cast<uint32_t>(block) ? uint64_t{words[LOW + 1]} << 32 | words[LOW] : 0;
}

Samplers::Place Samplers::place(size_t sampler, uint64_t block) const {
    const uint64_t slot = block % ring_blocks_;
    return {samplers_[sampler].bank, ring_address_ + slot * sizeof(SampleBlock), ring_blocks_ - slot};
}

namespace {

// Undoes RowWriter of kernels/sampler.cpp for one row of `count` words. `previous` holds the rotated words of the
// page's row before. Returns the end of the row, or null when it would pass `end`.
const uint8_t* decode_row(
    const uint8_t* data, const uint8_t* end, uint32_t count, uint32_t* previous, uint32_t* words, uint32_t& check) {
    const uint8_t* const classes = data;
    data += ::flight_recorder::sample_class_bytes(count);
    for (uint32_t i = 0; i < count; i++) {
        const uint32_t bytes = std::array{0, 1, 2, 4}[(classes[i / 4] >> (i % 4 * 2)) & 3];
        if (data + bytes > end) {
            return nullptr;
        }
        uint32_t code = 0;
        std::memcpy(&code, data, bytes);  // both sides are little-endian
        data += bytes;
        previous[i] += code >> 1 ^ (0 - (code & 1));
        words[i] = std::rotr(previous[i], 1);
        check ^= words[i];
    }
    return data;
}

}  // namespace

uint32_t Samplers::take(size_t sampler, uint64_t first, std::span<const std::byte> blocks, uint32_t stretch) {
    const std::vector<uint32_t>& counts = samplers_[sampler].counts;
    const auto pages = static_cast<uint32_t>(counts.size());
    uint32_t intact = 0;
    rows_.clear();
    for (size_t i = 0; i < blocks.size() / sizeof(SampleBlock); i++) {
        const auto* data = reinterpret_cast<const uint8_t*>(blocks.data()) + i * sizeof(SampleBlock);
        SampleBlock header;
        constexpr size_t HEADER_BYTES = offsetof(SampleBlock, data);
        std::memcpy(static_cast<void*>(&header), data, HEADER_BYTES);
        std::array<uint32_t, HEADER_BYTES / sizeof(uint32_t)> words;
        std::memcpy(words.data(), data, HEADER_BYTES);
        uint32_t check = 0;
        std::ranges::for_each(words, [&](uint32_t word) { check ^= word; });
        // A block that the sampler has overwritten since has a later number.
        if (check != 0 || header.number != static_cast<uint32_t>(first + i) || header.bytes > sizeof(header.data)) {
            continue;
        }
        const size_t rows_before = rows_.size();
        const uint8_t* next = data + HEADER_BYTES;
        const uint8_t* const end = next + header.bytes;
        std::array<std::array<uint32_t, SAMPLE_WORDS>, SAMPLE_PAGES> previous{};
        for (uint32_t row = 0; row < header.rows && next != nullptr; row++) {
            const uint32_t page = (header.first + row) % pages;
            SampledRow& out = rows_.emplace_back(SampledRow{
                .opening = opening_,
                .chip = static_cast<uint32_t>(chip_),
                .stretch = stretch,
                .sampler = static_cast<uint32_t>(sampler),
                .index = header.first + row,
                .page = page});
            next = decode_row(
                next,
                end,
                ::flight_recorder::SAMPLE_HEAD_WORDS + counts[page],
                previous[page].data(),
                out.words,
                check);
        }
        if (next == end && check == header.words) {
            intact++;
        } else {
            rows_.resize(rows_before);
        }
    }
    rows_taken_ += rows_.size();
    recorder_.samples.append(std::span<const SampledRow>(rows_));
    return intact;
}

uint64_t Samplers::written_bytes() const {
    uint64_t blocks = 0;
    for (const Sampler& sampler : samplers_) {
        blocks += sampler.written;
    }
    return blocks * sizeof(SampleBlock);
}

void Cursor::keep(Range range) {
    if (range.first == range.second) {
        return;
    }
    if (earlier.size() == MOST) {
        earlier.pop_front();
    }
    earlier.push_back(range);
}

void Cursor::open(uint64_t at) {
    keep({begin, end});
    begin = end = at;
}

std::vector<Cursor::Range> Cursor::claim(uint64_t from, uint64_t to) {
    std::vector<Range> parts;
    if (from < to) {
        parts.emplace_back(from, to);
    }
    const auto take_out = [&](const Range& read) {
        std::vector<Range> rest;
        for (const auto& [low, high] : parts) {
            if (const uint64_t left = std::min(high, read.first); low < left) {
                rest.emplace_back(low, left);
            }
            if (const uint64_t right = std::max(low, read.second); right < high) {
                rest.emplace_back(right, high);
            }
        }
        parts = std::move(rest);
    };
    take_out({begin, end});
    std::ranges::for_each(earlier, take_out);
    std::ranges::for_each(parts, [&](const Range& part) { keep(part); });
    if (to > end) {
        open(to);
    }
    return parts;
}

}  // namespace tt::tt_metal::flight_recorder
