# TT-Metal patches

Search the channel checkout for the symbol in each row. Compare the result with the upstream tag in `pixi.toml`. The shared `fork` branch contains no TT-Metal source.

| Type | Change | Source key |
| --- | --- | --- |
| Bug fix | Keep host command queues clear of [remote transfers](#remote-transfers) | `eth_routing_buffers_start` |
| Bug fix | Keep a remote read on its own Ethernet core on stable | `fix_umd_read_buffer` |
| Bug fix | Retry a split clock read if the high word changes while reading the low word | `read_wall_clock` |
| Bug fix | Calibrate [each chip's worker clock](#hardware-timing) separately | `syncDeviceHost` |
| Bug fix | Wait for each simulated core to finish writing markers after it reports completion | `WaitForSimulatorProfilerFlush` |
| Bug fix | Create the Tracy viewer's trace folder when a capture is copied, not when TTNN is imported | `PROFILER_WASM_TRACES_DIR` |
| Simulation | Use a nominal rate for ticks when the simulator has no measured clock | `profiler_aiclk_mhz` |
| Feature | Record operations, host events and optional register samples on stable | [Flight Recorder](flight-recorder.md) |
| Packaging | Include transformer models, SFPI, Tracy tools, viewer and licenses | `setup.py`, `BUNDLE_SFPI`, `tracy_licenses` |

## Hardware timing

A worker and an Ethernet core can start counting at different times. A clock offset between two Ethernet cores cannot place worker events across chips. Check each chip against the host independently. NoC traces retain separate chip clocks.

Clock frequency can change under load. Tracy uses clock readings at profiler reads to update the mapping. The midpoint of a host read can be off by half its duration. Interpolation cannot recover frequency changes between readings.

Device markers store 44 clock bits. On Wormhole and Blackhole hardware, `marker_cycles` uses the high word read from the same core after capture to recover the latest matching timestamp. Read markers within one wrap period (about five hours at 1 GHz). With watcher NoC checks enabled or on a simulator, the profiler keeps the 44-bit value. Worker calibration cannot establish the exact placement of Ethernet zones.

## Simulator and older builds

Check the source before comparing channels. The following changes retire older behavior where the corresponding symbols are gone.

| Older behavior | Replacement | What to verify |
| --- | --- | --- |
| `is_simulator` forces tensor conversion on the host | TTNN uses the hardware conversion path | Compare FP32 and BF16 output with the pinned simulator. Device conversion can be slower. |
| A zero-length NoC write guard skips an empty flush | Upstream write path | Check marker counts after the last core flushes. |
| `DiscardDeviceProfiler` clears markers without exporting them | Read the profiler at a phase boundary | A read can stall the workload. Keep reads outside Metal trace capture. |
| `simulator_clock.hpp` fits simulated ticks to host time | Nominal ticks | Compare event order. Host polling advances the simulator, so tick duration cannot predict hardware latency. |
| `remote_clock_offset` subtracts a measured offset | Compare anchor and marker timestamps at the same width | Check both chips across the 44-bit boundary. |

## Remote transfers

UMD moves blocks of more than 1 KiB to and from a remote Wormhole chip through host buffers at `0x38000000`, 896 MiB into host channel 0. Upstream gives the whole 1 GiB of that channel to the command queue of the PCIe chip, so the buffers lie inside its completion queue.

A large host read of chip 1 could then change a result of chip 0 that was on its way to the host. On an N300 with the recorder on, 2 of 1,024 tensor reads were wrong and 384 records were damaged. An Inkling server crashed twice after about 20 seconds. The profiler and DPRINT use the same read path.

The patch ends the queues at the start of the buffers on every chip behind a PCIe chip that also serves remote ones. A cap for the PCIe chip alone is wrong, because its dispatch kernels use its own queue size for the chips they serve. `TT_METAL_CQ_SIZE_OVERRIDE` skips the patch, so keep its value times the number of queues at 939524096 or less. Remove the patch when upstream reserves the buffers.

### Remote reads and queued writes

[UMD #4279](https://github.com/tenstorrent/tt-umd/issues/4279) occurs inside the reserved region. Each Ethernet core has its own slots for transfers. A Wormhole read used core 0's slot even when another core handled the read. That could replace data waiting for core 0 to send. Limiting the command queue cannot prevent this overwrite.

On stable, `fix_umd_read_buffer` in `tt_metal/third_party/CMakeLists.txt` compiles a copy of the UMD source with the same per-core address calculation as the write path. The submodule stays clean. When upgrading UMD, check `read_non_mmio` and drop the build fix once upstream selects the correct slot.

To check the fix on a two-chip Wormhole simulator, queue a 128 KiB write to the remote chip. Immediately read 32 KiB from a different address with a distinct pattern. Flush, then compare the entire write. Vary the starting queue slot and check the same sequence with a flush before the read. A single passing iteration can miss the collision.
