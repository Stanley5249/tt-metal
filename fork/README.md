# tt-metal fork

Use the [Flight Recorder](flight-recorder.md) on stable for hardware workloads. Use Tracy on hardware or [ttsim](https://github.com/Stanley5249/ttsim/releases) for individual zones. The wheel bundles the Tracy tools, viewer and SFPI compiler.

## Use a release

Choose a stable release or nightly prerelease from [Releases](https://github.com/Stanley5249/tt-metal/releases). On x86-64 Linux, add two assets from **the same tag** to your Pixi workspace.

1. Install the TTNN wheel as a Python dependency.
2. Install the `tt-metal` Conda package for the native libraries the wheel loads.

See a [working Pixi manifest](https://github.com/Stanley5249/tt-models/blob/c66097a56be711064c945b403a2cd70eaf89074f/pyproject.toml#L48-L66) for the package URLs, Conda checksum and activation settings. The example uses Python 3.12. Match the Python version to the wheel tag.

For simulation, use the [simulator setup](#use-ttsim-with-a-wheel) to match the library and SoC descriptor to your TTNN release.

## Compared with upstream wheels

| Aspect                     | Upstream PyPI wheel  | Fork release wheel                 |
| -------------------------- | -------------------- | ---------------------------------- |
| Tracy                      | off                  | on                                 |
| Multihost MPI              | on, bundled          | off                                |
| SFPI compiler              | installed separately | bundled                            |
| Tracy tools and viewer     | not included         | bundled                            |
| tt_transformers' `models/` | requires a checkout  | bundled                            |
| Platform tag               | `manylinux`          | `linux_x86_64`, needs Pixi runtime |
| Version                    | upstream tag         | upstream version plus `+conda.N`   |

See the [patch index](patches.md) for behavior changes, the affected channels and what to check during an upgrade.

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

Use Git, [Pixi](https://pixi.prefix.dev/latest/installation/) and a channel checkout. Run from the repository root.

```sh
pixi global install just ruff bun actionlint zizmor
git submodule update --init --recursive
git branch --track fork origin/fork  # once in a new clone
just build
just link-ttsim
just ci
```

The default simulator is Wormhole. Set `TTSIM_ARCH=bh` for Blackhole. Lower `TT_BUILD_JOBS` if memory runs short. Keep `build_Release/` and `runtime/` for editable TTNN. After switching channels, update submodules, rebuild and refresh the descriptor links.

## Branches

| Change | Where it belongs |
| --- | --- |
| Upstream release, pins and source patches | `stable` for release tags, `main` for nightly tags. Use `git cherry-pick -x` for source fixes shared by both. |
| Documentation, packaging, workflows and checks | The orphan branch `fork`. Create a checkout with `git worktree add .agents/worktrees/fork fork`, then merge `fork` into each channel. |

## Sync with upstream

From a clean channel with an `upstream` remote for tenstorrent/tt-metal and an authenticated GitHub CLI, run `pixi run --script fork/scripts/sync.py -- merge`. Append `--tag <tag>` for a specific upgrade.

- Exit 2 means a merge conflict. Resolve it, commit the merge and rerun sync.
- Keep the upstream SFPI and ttsim versions. If a patched simulator is pending, retry within the 48-hour window or follow the backfill instructions.
- Review the [patch index](patches.md) and inherited workflows. Run `just build && just link-ttsim && just ci`.

## Releases

Use `<upstream-tag>-conda.N`. Only the newest stable release gets the latest label. Keep [Conda dependencies](conda/recipe.yaml) and `feature.runtime` in sync. Pixi can reuse a cached package with the same name, version and build.

```sh
pixi global install gh uv git-cliff rattler-build
just build
pixi run --script fork/scripts/release.py prepare
```

Preparation tests the installed wheel outside the checkout. Review `dist/<tag>/notes.md` and `fork-manifest.json`. Edit the generated notes before publication. Push the reviewed channel commit, then run `pixi run --script fork/scripts/release.py publish`. If publication fails, inspect the draft before retrying. Keep published tags and assets intact.

Dispatching [fork-release](../.github/workflows/fork-release.yaml) publishes with generated notes. Keep inherited workflows disabled. Sync and release stop on active or unregistered upstream workflows. If GitHub blocks all runs, recheck these workflows before enabling runs.
