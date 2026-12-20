# Maintain the tt-metal fork

Use the [release packages](README.md#use-a-release) to run TTNN without a source build.

- [Build and test](#build-and-test)
- [Choose a branch](#branches)
- [Review patches](#patches)
- [Sync with upstream](#syncing-with-upstream)
- [Prepare and publish a release](#releases)
- [Manage workflows](#workflows)
- [Check build outputs and running viewers](#side-effects)

## Use ttsim with a wheel

Open `pixi.toml` at the tt-metal release tag and copy its `ttsim` Conda URL and checksum. The tag pins a patched build of the version in `tt_metal/ttsim-version`. For example, [this release](https://github.com/Stanley5249/tt-metal/blob/v0.83.0-conda.2/pixi.toml) pairs TTNN 0.83.0+conda.2 with ttsim 1.16.0+conda.1.

For one Wormhole chip, add these entries to the simulation environment's activation settings. Use `[tool.pixi.activation.env]` in `pyproject.toml` or `[activation.env]` in `pixi.toml`.

```toml
TT_METAL_SIMULATOR = "$CONDA_PREFIX/lib/ttsim/wh/libttsim_wh.so"
TT_METAL_SLOW_DISPATCH_MODE = "1"
TT_METAL_DISABLE_SFPLOADMACRO = "1"
```

In `pixi shell`, check that the descriptor comes from the installed wheel. If the library directory has no `soc_descriptor.yaml`, link it there. UMD looks for that name next to the library.

```sh
descriptor="$TT_METAL_RUNTIME_ROOT/tt_metal/soc_descriptors/wormhole_b0_80_arch.yaml"
test -f "$descriptor" && ln -s "$descriptor" "$(dirname "$TT_METAL_SIMULATOR")/soc_descriptor.yaml"
```

Use `blackhole_140_arch.yaml` and `lib/ttsim/bh/libttsim_bh.so` for Blackhole. In a source checkout, `just link-ttsim` handles both links.

## Build and test

[Install Pixi](https://pixi.prefix.dev/latest/installation/) and Git. Use a checkout of `stable` or `main` with its submodules. Run the commands from the repository root.

```sh
pixi global install just
git submodule update --init --recursive
just build
just link-ttsim
```

The default simulator is Wormhole. Set `TTSIM_ARCH=bh` for Blackhole. The simulator package has no Quasar library. Lower `TT_BUILD_JOBS` if the build runs out of memory.

In a fresh clone, run `git branch --track fork origin/fork` so the checks can find the shared files.

On `stable` and `main`, `just ci` includes the C++ clock tests. On `fork`, it checks the shared files and Python scripts without building TT-Metal.

```sh
pixi global install just ruff bun actionlint zizmor
just ci
```

## Branches

| Branch | Holds | Takes upstream from |
| --- | --- | --- |
| `stable` | default branch: upstream release, patches, pins, and fork | `v0.Y.Z` tags of upstream `stable` |
| `main` | the same on upstream's nightly line | `v0.Y.Z-devN` tags of upstream `main` |
| `fork` | orphan branch with only the fork-owned files | nothing |

Each channel merges its upstream tags and the shared `fork` branch. Keep the Pixi manifest, lockfile and source patches on each channel because the versions differ. `just check` compares shared files with the last `fork` commit the channel merged.

| Change | Method |
| --- | --- |
| fork-owned file | commit on `fork`, then `git merge fork` on the checked-out channel |
| upstream update | `pixi run --script fork/scripts/sync.py -- merge` on the checked-out channel |
| source fix, both | commit on one channel, `git cherry-pick -x` onto the other |
| source fix, one only | commit on that channel, and note it in the patch table |

Edit shared files in a separate worktree. Create it once with `git worktree add .agents/worktrees/fork fork`. Keep `AGENTS.md`, the justfile, formatter and workflow settings, `fork/` and the fork workflows there. Never merge a channel into `fork` or cherry-pick onto it. Preserve published commits and release tags.

To reuse a build when switching channels, run `git switch --recurse-submodules main` or substitute `stable`. Then run `just build && just link-ttsim` to refresh the build and simulator links.

Use `git log --first-parent stable` for channel history and `git log fork` for shared changes. Blame stops at the orphan root. The first fork commits name their source so you can look further back, for example with `git log c8db27d008e -- .github/scripts/fork-release.py`.

## Patches

Search the checked-out channel for a key to locate the patch.

| Patch | Key | Upstream files |
| --- | --- | --- |
| build tensors on the host under ttsim | `is_simulator` | `ttnn/core/tensor/py_to_tt_tensor.cpp` |
| read the wall clock without tearing | `read_wall_clock` | `tt_metal/hw/inc/api/debug/kernel_profiler.hpp`, `hostdev/split_counter.h` |
| skip zero-length profiler NoC writes | `noc_at_len_be=0` | `tt_metal/hw/inc/api/debug/kernel_profiler.hpp` |
| nominal AICLK for simulator ticks | `profiler_aiclk_mhz` | `tt_metal/impl/profiler/profiler_analysis.*`, `profiler.cpp` |
| wait for each ttsim core's profiler flush | `TT-SIM-PROFILER-SYNC` | `tt_metal/impl/profiler/tt_metal_profiler.cpp` |
| place ttsim device zones on host time in Tracy | `TT-SIM-PROFILER-SYNC` | `tt_metal/impl/profiler/`, `llrt/llrt.cpp`, `impl/program/slow_dispatch.cpp`, `impl/host_api/tt_metal.cpp` |
| place hardware device zones per chip and per read | `remote_clock_offset` | `tt_metal/impl/profiler/` |
| end the host queues below UMD's buffers | `eth_routing_buffers_start` | `tt_metal/impl/dispatch/system_memory_manager.cpp` up to v0.83, `cq_backing.cpp` from v0.85 |
| on `stable` only: record every op, step, host event and chip clock into files of bounded size | `FLIGHT_RECORDER` | `tt_metal/impl/flight_recorder/`, `hw/inc/internal/profiler/flight_recorder.hpp`, `hw/inc/hostdev/flight_recorder.h`, `ttnn/core/flight_recorder.cpp`, with hooks in `brisc.cc`, `kernel_profiler.hpp`, `jit_build/build.cpp`, `distributed/`, `profiler_initializer.cpp` and `ttnn/api/ttnn/device_operation.hpp` |
| discard device markers without reading them | `DiscardMeshDeviceProfilerResults` | `tt_metal/impl/profiler/`, `ttnn/cpp/ttnn-nanobind/device.cpp`, `ttnn/ttnn/` |
| ship tt_transformers' `models/` for vLLM on ttsim | `model_params` | `setup.py`, `models/ttt_compat/tt/model_config.py` |
| bundle the SFPI compiler and licenses | `BUNDLE_SFPI` | `setup.py`, `tt_metal/sfpi-licenses/` |
| bundle the Tracy tools, viewer, and licenses | `tracy_licenses` | `setup.py` |
| build in pixi | `pixi` | `.gitattributes`, `.gitignore` |

Review the current channel against the upstream base recorded in `pixi.toml`. The last command compares two example patch sets. Substitute the current base tags for each channel.

```sh
base=v$(pixi workspace version get | sed 's/\.dev/-dev/')
git diff "$base" HEAD -- . ':!tt_metal/sfpi-licenses' ':!fork' ':!pixi.*'
git range-diff v0.82.0..stable v0.83.0-dev20261121..main -- . ':!tt_metal/sfpi-licenses' ':!fork' ':!pixi.*'
```

### Simulator timing

The simulator clock advances when the host reads the device. Its ticks have no fixed rate in host time. Tracy interpolates between host and simulator samples around program launches, waits and profiler reads. CSV files, ops reports and NoC traces keep raw ticks.

A host read can advance every chip on the same simulator clock. Sample every profiled device at each point, even when the host works on another chip. Each sample takes about three register reads per device, so the number of reads per program grows roughly with the square of the device count.

BRISC reports completion before the profiler flush. A profiler read or discard must poll each core to let the simulator finish the flush. A discard fails if a core is still flushing, so markers cannot leak into the next read. Remove this workaround when upstream flushes before reporting completion.

Tracy can spread the firmware end and flush zones after DONE across unrelated host work, such as compilation of the next operation. The upstream ops report also fails on eager operations whose device markers were discarded. Use a separate report for those captures.

### Hardware timing

Worker and Ethernet counters on one chip can start at different times. Each chip therefore synchronizes its workers with the host at mesh open and close. Multi-chip NoC traces retain separate chip clocks.

AICLK can drop under load. A single fit at mesh open can drift by hundreds of milliseconds over minutes. Mid-run reads and `DiscardDeviceProfiler` take a fresh anchor per chip using the fastest of eight tear-free worker clock reads. For remote chips, subtract the constant register offset measured after the opening sync.

Tracy interpolates between anchors and uses the opening slope outside them. A midpoint can be off by half the logged read latency, about 4 µs over PCIe and up to a few hundred µs over Ethernet. Interpolation cannot recover rate changes between anchors.

Sampling launches no kernel and writes no profiler buffer. Mid-run reads and discards reject active Metal trace capture. The final read at mesh close still works. Accumulate mode skips the opening sync and keeps the previous placement.

### Host queues next to a remote chip

UMD moves blocks of more than 1 KiB to and from a remote Wormhole chip through host buffers at `0x38000000`, 896 MiB into host channel 0. Upstream gives the whole 1 GiB of that channel to the command queue of the PCIe chip, so the buffers lie inside its completion queue.

A large host read of chip 1 could then change a result of chip 0 that was on its way to the host. On an N300 with the recorder on, 2 of 1,024 tensor reads were wrong and 384 records were damaged. An Inkling server crashed twice after about 20 seconds. The profiler and DPRINT use the same read path.

The patch ends the queues at the start of the buffers on every chip behind a PCIe chip that also serves remote ones. A cap for the PCIe chip alone is wrong, because its dispatch kernels use its own queue size for the chips they serve. `TT_METAL_CQ_SIZE_OVERRIDE` skips the patch, so keep its value times the number of queues at 939524096 or less. Remove the patch when upstream reserves the buffers.

### Flight recorder

The flight recorder replaces zone markers when you want to watch a whole workload instead of a few steps. Set `TT_METAL_FLIGHT_RECORDER` to an existing directory. Each process then writes a folder `<pid>/` there:

| File | Content |
| --- | --- |
| `<stream>.<number>` | Rows of one kind, such as op records, trace replays or host events. The header of each file names its columns as a numpy dtype. |
| `definitions.jsonl` | Names of ops, traces and events, and the settings of each opened chip. |

A stream is a series of files that only grow. A reader may copy rows at any time, also after the process crashed, and deletes the files it has finished. Without a reader, the process deletes its oldest files to stay inside the buffer size. `stream.hpp` and `hostdev/flight_recorder.h` define the rows.

| Variable | Default | Meaning |
| --- | --- | --- |
| `TT_METAL_FLIGHT_RECORDER_LEVEL` | 1 | 1 records op times, engine counters and NoC words. 2 also times every blocking wait in data movement kernels and keeps the marks that kernels set. |
| `TT_METAL_FLIGHT_RECORDER_BUFFER_MB` | 64 | Most bytes that the files of a process hold. |
| `TT_METAL_FLIGHT_RECORDER_READ` | none | Registers to read from the host and the milliseconds between reads, such as `firmware=100,dram=100,eth=100`. Wormhole only. |

Every core writes one record per op into a ring in DRAM, and a mark per trace replay into L1. BRISC firmware does this after it has reported that the core is done, so a record delays only the next launch on that core. The device never waits for the host. The host reads the marks and all new records every 50 ms.

A ring holds a core's newest records, 8,192 or more with `TT_METAL_PROFILER_PROGRAM_SUPPORT_COUNT=5000`. When a chip records faster than its link carries, the reader skips to the newest records and counts the others as overwritten in the `telemetry` stream. The records after a skip have a higher `stretch`. Losses come at the busiest moments, so averages over a recording with many of them are not fair.

`TT_METAL_FLIGHT_RECORDER_READ` adds a `readings` stream. Each row has the raw words of one read and the host time before and after it. `source` lines in `definitions.jsonl` give the tile, address and names of the words.

| Group | Registers |
| --- | --- |
| `firmware` | The status block with clock, power, current, temperature and faults. The firmware updates it about every 100 ms. Its clock is about 14 MHz above the one that the cycle counter shows, and holds only for that moment. |
| `dram` | The NoC counters of every DRAM tile, in words of 32 bytes |
| `eth` | Words of 16 bytes that each active Ethernet channel sent and received |

The counters wrap at 32 bits, so keep less than 4 seconds between reads. Reads every 100 ms left the Gemma 4 step time below unchanged within the spread between runs. Reads every 5 ms made it 2.7% longer.

When a chip stops answering, its reader writes an `unreadable` line with the last time it was read into `definitions.jsonl` and ends. The workload and the readers of other chips continue.

A record starts when the dispatcher lets the op run. A core loads its next op while the one before still runs on other cores, so the launch message arrives too early to time anything.

At level 2 a kernel on any RISC can set ten values per core and op, numbered 0 to 9. At level 1 both macros compile to nothing.

```cpp
{
    FLIGHT_SPAN(0);  // adds the time until the end of this block
    cb_wait_front(CB_WEIGHTS, 1);
}
FLIGHT_POINT(1);  // keeps the time since the op began, the last one if it runs again
```

[tt-warm](https://github.com/Stanley5249/tt-warm) collects these files and answers questions about them.

Decoding Gemma 4 from a trace on an N300, level 1 made a step 0.13% longer and level 2 0.5%. Inkling 2 Mini took 0.6% longer at level 1. Servers of these models took 0.14% and 2.5% longer at level 1. Two thirds of the cost on the Inkling server comes from reading chip 1, which shares the Ethernet link with the model. Smaller reads cost about as much. Level 2 makes kernels larger. Binaries that no longer fit in the kernel config ring in L1 are sent again before each launch, which can cost more than the waits being measured. The `trace.launch` events show the bytes sent again for each op.

The recorder uses the L1 and DRAM buffers of the marker profiler, so one process can run only one of them. It covers Tensix worker cores and leaves out Ethernet and dispatch cores.

## Syncing with upstream

Use a clean channel checkout with an `upstream` remote for tenstorrent/tt-metal and a current local `fork` branch. Authenticate the [GitHub CLI](https://cli.github.com/) for repository reads. This example updates the nightly channel locally.

```sh
pixi global install gh
gh auth status
git switch --recurse-submodules main
git pull --ff-only
pixi run --script fork/scripts/sync.py -- merge
```

The script selects the latest published tag for the channel. Append `--tag <tag>` to select a specific forward upgrade. Keep the upstream SFPI and ttsim versions. If a merge conflict stops the script with status 2, resolve it, commit the merge and repeat the sync.

If the simulator version changes, sync waits up to 48 hours after the upstream release for a patched build. A waiting run leaves the channel unchanged. Retry later or follow the reported backfill instructions. An unchanged simulator version keeps its current build.

Review the diff and [inherited workflows](#workflows). Run `just build && just link-ttsim && just ci` before pushing the channel.

## Releases

Tags use `<upstream-tag>-conda.N`. Wheel versions use `+conda.N` and replace `-dev` with `.dev`. Only the newest stable release takes GitHub's latest label.

Prepare locally from a channel checkout with GitHub read access. The [release script](scripts/release.py) packages the last build, so rebuild first.

```sh
pixi global install gh uv git-cliff rattler-build
just build
pixi run --script fork/scripts/release.py prepare
```

Review `dist/<tag>/notes.md` and `fork-manifest.json`. Preparation checks the Conda package and tests the installed wheel on the Wormhole simulator outside the checkout. This prevents the source tree from hiding missing imports. Downstream projects test profiler captures separately.

Preparation leaves GitHub unchanged and stops if local notes already exist. Edit the notes in place. To publish, use an account with write access and push the prepared commit to its channel.

```sh
git push origin HEAD
pixi run --script fork/scripts/release.py publish
```

Publication checks the uploaded assets against the manifest before making the draft public. If publication fails, inspect the draft named by the next run. After confirming it belongs to this attempt, delete only that draft with `gh release delete <tag> -R Stanley5249/tt-metal` and retry `publish`. Keep published tags and assets intact.

When runtime dependencies change, update both the [Conda recipe](conda/recipe.yaml) and `feature.runtime` in the channel's `pixi.toml`. Pixi caches packages by name, version and build. A local rebuild with the same identity can reuse an older cached package.

## Workflows

The [checks workflow](../.github/workflows/fork-checks.yaml) runs on pushes. Dispatching the [release workflow](../.github/workflows/fork-release.yaml) authorizes publication with the generated notes. Use `gh workflow run fork-release.yaml -R Stanley5249/tt-metal` for the default branch or add `--ref main` for nightly. Use local preparation if you need to edit notes first.

Keep inherited upstream workflows disabled. Sync and release stop if GitHub lists one as active or has yet to register it. When GitHub blocks all runs, the scripts warn instead. Recheck inherited workflows before enabling runs.

Disable an active workflow with `gh workflow disable <path> -R Stanley5249/tt-metal`. For an unregistered path, first register a no-op workflow at that path on a temporary branch. Limit its trigger to pushes to that branch. Disable the registered workflow, remove the temporary branch and retry.

## Side effects

The first build can take about half an hour. Keep `build_Release/` and `runtime/` for the editable TTNN install. If a Clang update causes a precompiled header version error, run `find build_Release -name cmake_pch.hxx.pch -delete` before rebuilding.

The `default` environment uses editable TTNN. The `wheel` environment isolates release tests from that checkout. Both `just link-ttsim` and release preparation link the checkout's SoC descriptors into the corresponding environment under `lib/ttsim/<arch>/`. Moving the checkout can break those links.

Release preparation writes `build_wheel/`, `build_conda/` and `dist/<tag>/`. Keep reviewed notes and manifests. Check `generated/` and `build/profiler/build_wasm/traces/` for captures before removing build outputs.

The Tracy viewer keeps running after capture on HTTP port 8080 and WebSocket port 8081 by default. Identify the `serve_wasm.py` process for your checkout before using `kill <PID>`. Deleting a trace leaves the server running.

```sh
ps -eo pid,args | rg '[s]erve_wasm.py|[p]ython.*tracy|[n]inja|[c]make --build'
du -sh .pixi/envs/* fork/.pixi/envs/* build_Release runtime generated dist build_wheel build_conda 2>/dev/null
du -sh ~/.cache/cpm ~/.cache/ccache ~/.cache/tt-metal-cache ~/.cache/rattler ~/.cache/uv 2>/dev/null
```

Removing the CPM cache forces new source downloads. Clearing ccache forces recompilation. Pixi can hard-link files across environments and caches, so adding their sizes can overstate disk use. On WSL, removing files may leave the virtual disk at its previous size.
