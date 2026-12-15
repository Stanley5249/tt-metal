# tt-metal fork

Run TTNN with Tracy on Tenstorrent hardware or [ttsim](https://github.com/Stanley5249/ttsim/releases). The wheel bundles the Tracy tools, viewer and SFPI compiler.

## Use a release

Choose a stable release or nightly prerelease from [Releases](https://github.com/Stanley5249/tt-metal/releases). On x86-64 Linux, add two assets from **the same tag** to your Pixi workspace.

1. Install the TTNN wheel as a Python dependency.
2. Install the `tt-metal` Conda package for the native libraries the wheel loads.

See a [working Pixi manifest](https://github.com/Stanley5249/tt-models/blob/c66097a56be711064c945b403a2cd70eaf89074f/pyproject.toml#L48-L66) for the package URLs, Conda checksum and activation settings. The example uses Python 3.12. Match the Python version to the wheel tag.

For simulation, use the [simulator setup](maintenance.md#use-ttsim-with-a-wheel) to match the library and SoC descriptor to your TTNN release.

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

## Patches

- **Simulation** builds tensors on the host, uses a nominal clock rate for ticks and waits for each core to flush its profiler data.
- **Flight recorder** writes every op, host event and chip clock reading to a bounded ring while the workload runs.
- **Profiling** reads the wall clock without tearing, skips zero-length NoC writes and lets callers discard device markers.
- **Tracy** maps simulator events to host time and synchronizes hardware timestamps per chip and per read.
- **Packaging** adds Pixi builds, `tt_transformers` models, SFPI, Tracy and their licenses.

See the [patch index](maintenance.md#patches) for source files and the [timing notes](maintenance.md#simulator-timing) for limits on trace comparisons.

## Build and test

Follow the [build guide](maintenance.md#build-and-test) to compile a channel or run the fork checks. The [branch guide](maintenance.md#branches) explains which changes belong on `fork`, `stable` or `main`.

## Releases

[Sync with upstream](maintenance.md#syncing-with-upstream), then [prepare and publish a release](maintenance.md#releases). Check [inherited workflows](maintenance.md#workflows) before pushing or tagging.
