// SPDX-FileCopyrightText: © 2026 Tenstorrent AI ULC
//
// SPDX-License-Identifier: Apache-2.0

#include "impl/flight_recorder/readings.hpp"

#include <algorithm>
#include <array>
#include <atomic>
#include <charconv>
#include <cstdlib>
#include <string_view>
#include <utility>

#include <fmt/format.h>
#include <nlohmann/json.hpp>
#include <tt-metalium/experimental/flight_recorder.hpp>
#include <tt_stl/assert.hpp>
#include <tt-umd-workload/cluster.hpp>
#include <tt-umd/firmware_telemetry/smbus_arc_telemetry_reader.hpp>

#include "device/device_impl.hpp"
#include "impl/flight_recorder/recorder.hpp"
#include "llrt/tt_cluster.hpp"

namespace tt::tt_metal::flight_recorder {

using experimental::flight_recorder::now_ns;
using tt::umd::CoreCoord;

namespace {

// The words of Wormhole's firmware block, by their place. The first one is a marker, so a reader can tell a block that
// slipped. tt-umd's reader for newer firmware numbers the same names differently, so never use its tags here.
constexpr std::array FIRMWARE_WORDS{
    "ENUM_VERSION",
    "DEVICE_ID",
    "ASIC_RO",
    "ASIC_IDD",
    "BOARD_ID_HIGH",
    "BOARD_ID_LOW",
    "ARC0_FW_VERSION",
    "ARC1_FW_VERSION",
    "ARC2_FW_VERSION",
    "ARC3_FW_VERSION",
    "SPIBOOTROM_FW_VERSION",
    "ETH_FW_VERSION",
    "DM_BL_FW_VERSION",
    "DM_APP_FW_VERSION",
    "DDR_STATUS",
    "ETH_STATUS0",
    "ETH_STATUS1",
    "PCIE_STATUS",
    "FAULTS",
    "ARC0_HEALTH",
    "ARC1_HEALTH",
    "ARC2_HEALTH",
    "ARC3_HEALTH",
    "FAN_SPEED",
    "AICLK",
    "AXICLK",
    "ARCCLK",
    "THROTTLER",
    "VCORE",
    "ASIC_TEMPERATURE",
    "VREG_TEMPERATURE",
    "BOARD_TEMPERATURE",
    "TDP",
    "TDC",
    "VDD_LIMITS",
    "THM_LIMITS",
    "WH_FW_DATE",
    "ASIC_TMON0",
    "ASIC_TMON1",
    "MVDDQ_POWER",
    "GDDR_TRAIN_TEMP0",
    "GDDR_TRAIN_TEMP1",
    "BOOT_DATE",
    "RT_SECONDS",
    "ETH_DEBUG_STATUS0",
    "ETH_DEBUG_STATUS1",
    "TT_FLASH_VERSION",
    "ETH_LOOPBACK_STATUS",
    "ETH_LIVE_STATUS",
    "FW_BUNDLE_VERSION"};

// Every NoC interface counts 32-byte words since reset; noc_parameters.h numbers the counters. The block starts and
// ends at multiples of 32 bytes, because a remote chip sends any other block one word at a time.
constexpr uint32_t FIRST_COUNTER = 0x30;
constexpr std::array DRAM_WORDS{
    "atomic_responses",
    "write_acks",
    "read_responses",
    "read",
    "requests",
    "read_requests",
    "atomics",
    "atomics_posted",
    "write",
    "write_posted",
    "write_requests",
    "write_requests_posted",
    "writes_started",
    "writes_started_posted",
    "unnamed_3e",
    "unnamed_3f"};
// The three tiles of a DRAM channel answer for all of their interfaces at this address.
constexpr uint64_t DRAM_INTERFACES = 0x100080000;
constexpr uint64_t DRAM_INTERFACE_STRIDE = 0x8000;
constexpr uint64_t COUNTERS = 0x200;

// The Ethernet controller counts 16-byte words of each of the two queues that TT-Metal uses.
constexpr std::array ETH_REGISTERS{
    std::pair{"sent", uint64_t{0xFFB90040}}, std::pair{"received", uint64_t{0xFFB92014}}};
constexpr uint64_t ETH_QUEUE_STRIDE = 0x1000;

uint32_t new_source() {
    static std::atomic<uint32_t> next = 0;
    return next++;
}

}  // namespace

Readings::Readings(Recorder& recorder, const Cluster& cluster, const Device& device, uint8_t opening) :
    recorder_(recorder), cluster_(cluster), chip_(device.id()), opening_(opening) {
    const char* value = std::getenv("TT_METAL_FLIGHT_RECORDER_READ");
    std::string_view wanted = value != nullptr ? value : "";
    while (!wanted.empty()) {
        const std::string_view item = wanted.substr(0, wanted.find(','));
        wanted.remove_prefix(std::min(item.size() + 1, wanted.size()));
        const std::string_view name = item.substr(0, item.find('='));
        const std::string_view number = item.substr(std::min(name.size() + 1, item.size()));
        uint64_t period_ms = 0;
        const auto [end, error] = std::from_chars(number.data(), number.data() + number.size(), period_ms);
        TT_FATAL(
            error == std::errc() && end == number.data() + number.size() && period_ms > 0 &&
                (name == "firmware" || name == "dram" || name == "eth"),
            "TT_METAL_FLIGHT_RECORDER_READ takes firmware, dram and eth, each with milliseconds such as dram=100, "
            "not '{}'",
            item);
        TT_FATAL(cluster_.arch() == tt::ARCH::WORMHOLE_B0, "TT_METAL_FLIGHT_RECORDER_READ knows only Wormhole");
        Group& group = groups_.emplace_back(name == "firmware" ? firmware() : name == "dram" ? dram() : eth(device));
        group.period_ns = period_ms * 1'000'000;
        recorder_.define(nlohmann::json{
            {"kind", "reading"},
            {"opening", opening_},
            {"chip", chip_},
            {"group", name},
            {"period_ns", group.period_ns}}
                             .dump());
    }
}

Readings::Group Readings::firmware() const {
    const auto tile = cluster_.get_soc_desc(chip_).get_cores(CoreType::ARC, CoordSystem::NOC0).front();
    const Block block{
        new_source(),
        tile,
        tt::umd::SmBusArcTelemetryReader::DEFAULT_TELEMETRY_NOC_ADDR,
        static_cast<uint32_t>(FIRMWARE_WORDS.size())};
    recorder_.define(nlohmann::json{
        {"kind", "source"},
        {"id", block.source},
        {"opening", opening_},
        {"chip", chip_},
        {"group", "firmware"},
        {"x", tile.x},
        {"y", tile.y},
        {"address", block.address},
        {"words",
         FIRMWARE_WORDS}}.dump());
    return {.period_ns = 0, .blocks = {block}};
}

Readings::Group Readings::dram() const {
    const metal_SocDescriptor& soc = cluster_.get_soc_desc(chip_);
    const auto tiles = soc.get_cores(CoreType::DRAM, CoordSystem::NOC0);
    const auto channel = [&](const CoreCoord& tile) { return soc.translate_coord_to(tile, CoordSystem::LOGICAL).x; };
    // The bank that kernels reach through a tile, or -1.
    const auto bank_of = [&](const CoreCoord& tile, uint8_t noc) {
        for (int view = 0; view < static_cast<int>(soc.get_num_dram_views()); view++) {
            const auto at = soc.get_preferred_worker_core_for_dram_view(view, noc);
            if (at.x == tile.x && at.y == tile.y) {
                return view;
            }
        }
        return -1;
    };
    Group group{};
    for (const CoreCoord& tile : tiles) {
        // Reading a register keeps a DRAM tile from serving data for about 100 cycles. Each channel has a tile that
        // serves no bank on NoC 0, so that one answers for all three.
        const auto quiet = std::ranges::find_if(
            tiles, [&](const CoreCoord& other) { return channel(other) == channel(tile) && bank_of(other, 0) < 0; });
        for (uint8_t noc = 0; noc < 2; noc++) {
            constexpr std::array<uint32_t, 3> PLACE{2, 0, 1};  // of the rows that are 0, 1 and 2 modulo 3
            const uint64_t interface = DRAM_INTERFACES + (PLACE[tile.y % 3] * 2 + noc) * DRAM_INTERFACE_STRIDE;
            const Block& block = group.blocks.emplace_back(
                new_source(),
                quiet != tiles.end() ? *quiet : tile,
                interface + COUNTERS + FIRST_COUNTER * sizeof(uint32_t),
                static_cast<uint32_t>(DRAM_WORDS.size()));
            nlohmann::json line{
                {"kind", "source"},
                {"id", block.source},
                {"opening", opening_},
                {"chip", chip_},
                {"group", "dram"},
                {"x", tile.x},
                {"y", tile.y},
                {"noc", noc},
                {"channel", channel(tile)},
                {"address", block.address},
                {"words", DRAM_WORDS}};
            if (const int bank = bank_of(tile, noc); bank >= 0) {
                line["bank"] = bank;
            }
            recorder_.define(line.dump());
        }
    }
    return group;
}

Readings::Group Readings::eth(const Device& device) const {
    const metal_SocDescriptor& soc = cluster_.get_soc_desc(chip_);
    Group group{};
    for (const tt::tt_metal::CoreCoord& logical : device.get_active_ethernet_cores()) {
        const auto place = soc.get_physical_ethernet_core_from_logical(logical);
        const CoreCoord tile(place.x, place.y, CoreType::ETH, CoordSystem::NOC0);
        for (uint32_t queue = 0; queue < 2; queue++) {
            for (const auto& [name, address] : ETH_REGISTERS) {
                const Block& block =
                    group.blocks.emplace_back(new_source(), tile, address + queue * ETH_QUEUE_STRIDE, 1u);
                recorder_.define(nlohmann::json{
                    {"kind", "source"},
                    {"id", block.source},
                    {"opening", opening_},
                    {"chip", chip_},
                    {"group", "eth"},
                    {"x", tile.x},
                    {"y", tile.y},
                    {"channel", logical.y},
                    {"queue", queue},
                    {"address", block.address},
                    {"words",
                     {name}}}.dump());
            }
        }
    }
    return group;
}

void Readings::poll(bool all) {
    for (Group& group : groups_) {
        const uint64_t now = now_ns();
        if (now < group.due_ns && !all) {
            continue;
        }
        group.due_ns = now + group.period_ns;
        for (const Block& block : group.blocks) {
            words_.assign(block.words, 0);
            ReadingRow row{.source = block.source, .opening = opening_, .chip = static_cast<uint32_t>(chip_)};
            row.before_ns = now_ns();
            const auto bytes = static_cast<uint32_t>(block.words * sizeof(uint32_t));
            if (cluster_.get_associated_mmio_device(chip_) == chip_) {
                cluster_.get_driver()->read_from_device_reg(words_.data(), chip_, block.tile, block.address, bytes);
            } else {
                // The register call asks a remote chip for one word at a time, which takes ten times as long.
                cluster_.get_driver()->read_from_device(words_.data(), chip_, block.tile, block.address, bytes);
            }
            row.after_ns = now_ns();
            for (; row.first < block.words; row.first += std::size(row.words)) {
                const auto part = std::min<size_t>(block.words - row.first, std::size(row.words));
                std::ranges::fill(row.words, 0);
                std::copy_n(words_.begin() + row.first, part, row.words);
                recorder_.readings.append(row);
            }
        }
    }
}

}  // namespace tt::tt_metal::flight_recorder
