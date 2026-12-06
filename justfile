# Recipes of the Stanley5249/tt-metal fork. They live on the fork branch with
# the other fork-owned files, and each channel merges that branch. A channel
# has pixi.toml and the tt-metal source; the fork branch has neither, so
# link-ttsim and build only work on a channel. fork/README.md explains the
# branches.
#
# The formatters and linters touch only fork-owned files and pixi.toml, never
# upstream's: .oxfmtrc.json lists them for oxfmt, and ruff and pyrefly run in
# fork/, whose pyproject.toml holds their settings and the dev tools.

set minimum-version := "1.58.0"

# A git-ignored .env can override TT_BUILD_JOBS or any exported variable.
set dotenv-load
set unstable
set default-list
set lazy
set ignore-comments

[unix]
set shell := ["bash", "-euo", "pipefail", "-c"]

# Link the SOC descriptors beside ttsim, after pixi installs the environment
[group("setup")]
link-ttsim:
    pixi run --script fork/scripts/sync.py link-ttsim

# The defaults suit a 30 GB workstation; CI sets TT_BUILD_JOBS, CCACHE_MAXSIZE,
# and the cache folders instead. Unity builds of ttnn take several GB per job.
# ccache checks the compiler by content, because pixi install re-links clang
# when the other channel's lock installs, which the default mtime check misses.

# Build tt-metal with Tracy
[env("CCACHE_COMPILERCHECK", "content")]
[env("CMAKE_BUILD_PARALLEL_LEVEL", env("TT_BUILD_JOBS", "10"))]
[group("setup")]
build:
    pixi run ./build_metal.sh --enable-ccache --without-distributed \
        --cpm-source-cache {{ quote(env("CPM_SOURCE_CACHE", home_directory() / ".cache/cpm")) }} \
        --toolchain-path fork/cmake/x86_64-linux-clang-20-conda-toolchain.cmake

# Format Python, TOML, Markdown, YAML, JSON, and the justfile
[group("verify")]
[parallel]
fmt: _oxfmt (_ruff "format") _just-fmt

# Format, then apply automatic lint fixes
[group("verify")]
fix: fmt (_ruff "check" "--fix")

# Typecheck the fork's Python
[group("verify")]
[working-directory("fork")]
typecheck:
    pixi run pyrefly check --progress-bar=no --output-format=min-text

# Lint Python and the fork workflows
[group("verify")]
[parallel]
lint: (_ruff "check" "--output-format=concise") (_actionlint ".github/workflows/fork-*.yaml") (_zizmor "--offline" ".github/workflows/fork-*.yaml")

# Run the script tests, and on a channel the C++ host tests
[group("verify")]
[working-directory("fork")]
test:
    pixi run pytest --quiet

# Check formatting, types, lint, and fork-owned paths without changing files
[group("verify")]
[parallel]
check: (_oxfmt "--check") (_ruff "format" "--check") (_just-fmt "--check") typecheck lint _check-infra

# Run every source-preserving gate
[group("verify")]
[parallel]
ci: check test

# On the fork branch, HEAD is the fork commit, so this passes.
_check-infra:
    pixi run --script fork/scripts/sync.py check-infra

# Use the latest oxfmt release because formatting needs no project dependencies.
_oxfmt *args:
    bunx oxfmt@latest {{ args }}

[working-directory("fork")]
_ruff *args:
    ruff --quiet {{ args }}

_actionlint *args:
    actionlint {{ args }}

_zizmor *args:
    zizmor --quiet {{ args }}

_just-fmt *args:
    just --fmt {{ args }}
