# /// script
# requires-python = ">=3.12"
# dependencies = []
# ///
"""Prepare and publish a fork release of HEAD.

prepare numbers the release, packages the build of HEAD, smoke-tests the wheel
on the Wormhole simulator, and writes the packages and notes.md to dist/<tag>/
for review. publish sends that folder to GitHub.
"""

import argparse
import os
import re
import shutil
import subprocess
import sys
import zipfile
from pathlib import Path

from sync import (
    FORK_REPO,
    MANIFEST,
    UPSTREAM_REPO,
    activated,
    git,
    is_ancestor,
    link_ttsim,
    output,
    pins_ttsim,
    recorded_base,
    require_clean,
    run,
    version_key,
)

DIST = Path("dist")
FORK_TAG = re.compile(r"v\d+\.\d+\.\d+(-dev\d+)?-conda\.\d+")
SCRIPTS = Path(__file__).resolve().parent
# What a release must ship beside ttnn: the Tracy tools and viewer, the SFPI
# compiler, and the license texts of both.
WHEEL_FILES = (
    "ttnn/build/tools/profiler/bin/tracy-capture",
    "ttnn/build/tools/profiler/bin/tracy-csvexport",
    "ttnn/build/profiler/build_wasm/index.html",
    "ttnn/build/profiler/build_wasm/favicon.svg",
    "ttnn/build/profiler/build_wasm/tracy-profiler.js",
    "ttnn/build/profiler/build_wasm/tracy-profiler.wasm",
    "ttnn/build/profiler/licenses/tracy/LICENSE",
    "ttnn/build/profiler/licenses/tracy/public/libbacktrace/LICENSE",
    "ttnn/runtime/sfpi/compiler/bin/riscv-tt-elf-g++",
    "ttnn/runtime/sfpi/compiler/bin/riscv-tt-elf-as",
    "ttnn/runtime/sfpi/compiler/bin/riscv-tt-elf-ld",
    "ttnn/runtime/sfpi/LICENSE",
    "ttnn/runtime/sfpi/COPYING3",
    "ttnn/runtime/sfpi/COPYING3.LIB",
    "ttnn/runtime/sfpi/COPYING.NEWLIB",
    "ttnn/runtime/sfpi/COPYING.RUNTIME",
)


def next_tag(base: str, tags: list[str]) -> str:
    """Number a new release after every fork tag on base."""
    numbers = [version_key(t)[-1] for t in tags if t.startswith(f"{base}-conda.")]
    return f"{base}-conda.{max(numbers, default=0) + 1}"


def wheel_version(tag: str) -> str:
    """Return the wheel's PEP 440 version: -devN as .devN, and +conda.N."""
    return tag.removeprefix("v").replace("-dev", ".dev").replace("-conda", "+conda")


def takes_latest(tag: str, tags: list[str]) -> bool:
    """Whether GitHub should label tag as latest: the newest stable release."""
    stable = [t for t in tags if "-dev" not in t]
    return "-dev" not in tag and all(version_key(tag) >= version_key(t) for t in stable)


def fork_tags() -> list[str]:
    """Fetch the fork's release tags, which git-cliff also reads locally."""
    url = f"https://github.com/{FORK_REPO}.git"
    git("fetch", "-q", "--no-tags", url, "refs/tags/v*:refs/tags/v*")
    return [
        t for t in git("tag", "--list", "v*-conda.*").split() if FORK_TAG.fullmatch(t)
    ]


def checked_base() -> str:
    """Return the recorded upstream base, after checking what HEAD builds from it."""
    manifest = MANIFEST.read_text()
    base = recorded_base(manifest)
    if not git("tag", "--list", base):
        # A fork clone carries only fork tags.
        url = f"https://github.com/{UPSTREAM_REPO}.git"
        git("fetch", "-q", "--no-tags", url, "tag", base)
    if not is_ancestor(base, "HEAD"):
        sys.exit(f"error: pixi.toml names {base}, which HEAD does not contain")
    pins = ("tt_metal/sfpi-version", "tt_metal/ttsim-version")
    if git("diff", "--name-only", base, "HEAD", "--", *pins):
        sys.exit(f"error: {' and '.join(pins)} must match {base}")
    if not pins_ttsim(manifest, Path(pins[1]).read_text().strip()):
        sys.exit(
            "error: pixi.toml pins another ttsim version than upstream; run sync.py"
        )
    return base


def build_wheel(folder: Path, version: str) -> Path:
    """Package the current build as a ttnn wheel without compiling it again."""
    work = Path("build_wheel").resolve()
    shutil.rmtree(work, ignore_errors=True)
    work.mkdir()
    # setuptools writes into build/, which links to build_Release.
    config = work / "setup.cfg"
    config.write_text(
        f"[build]\nbuild_base = {work / 'build'}\n[egg_info]\negg_base = {work}\n",
        newline="\n",
    )
    # uv installs tt-metal's build requirements in isolation and builds for the
    # default environment's Python, which ttnn was compiled against.
    python = Path(activated("default")["CONDA_PREFIX"]) / "bin/python"
    env = os.environ | {
        "TT_FROM_PRECOMPILED_DIR": str(Path.cwd()),
        "SETUPTOOLS_SCM_PRETEND_VERSION": version,
        "DIST_EXTRA_CONFIG": str(config),
    }
    run("uv", "build", "--wheel", "--python", python, "--out-dir", folder, ".", env=env)
    shutil.rmtree(work)
    (wheel,) = folder.glob("ttnn-*.whl")
    return wheel


def build_conda(folder: Path, version: str) -> None:
    """Build the tt-metal metapackage with the wheel's version."""
    work = Path("build_conda").resolve()
    recipe = SCRIPTS.parent / "conda/recipe.yaml"
    env = os.environ | {"TT_METAL_VERSION": version}
    run("rattler-build", "build", "--recipe", recipe, "--output-dir", work, env=env)
    (package,) = (work / "noarch").glob(f"tt-metal-{version}-*.conda")
    shutil.copy2(package, folder)
    shutil.rmtree(work)


def smoke(folder: Path, wheel: Path) -> None:
    """Check the wheel's files, then install it and run smoke.py on Wormhole ttsim.

    rattler-build has already installed the conda package in a fresh environment
    and run the recipe's tests.
    """
    with zipfile.ZipFile(wheel) as archive:
        missing = set(WHEEL_FILES) - set(archive.namelist())
    if missing:
        sys.exit(f"error: {wheel.name} lacks: {', '.join(sorted(missing))}")
    run("pixi", "install", "--locked", "-e", "wheel")
    link_ttsim("wheel")
    env = activated("wheel", TTSIM_ARCH="wh")
    prefix = Path(env["CONDA_PREFIX"])
    python = prefix / "bin/python"
    # Reinstall, because a rerun of prepare keeps the same version.
    run(
        *("uv", "pip", "install", "--python", python),
        *("--reinstall-package", "ttnn", wheel),
    )
    # Point tt-metal at the wheel, as a consumer does, and run outside the
    # checkout, whose models/ and ttnn/ folders would shadow the wheel's.
    # conda links lib/python3.1 to lib/python3.12, so one folder appears twice.
    (home,) = {p.resolve() for p in prefix.glob("lib/python3.*/site-packages/ttnn/")}
    env |= {"TT_METAL_HOME": str(home), "TT_METAL_RUNTIME_ROOT": f"{home}/"}
    run(python, SCRIPTS / "smoke.py", env=env, cwd=folder.resolve())


def write_notes(path: Path, tag: str, base: str, tags: list[str]) -> None:
    """Write notes for the commits since base that no earlier fork release listed.

    After a sync, earlier releases sit on the old base inside the range, so
    git-cliff skips their tags by name.
    """
    merged = [t for t in tags if is_ancestor(t, "HEAD")]
    nearest = ("describe", "--tags", "--abbrev=0", "--match", "v*-conda.*", "HEAD")
    env = os.environ | {
        "GIT_CLIFF_SKIP_TAGS": "^(" + "|".join(map(re.escape, merged)) + ")$",
        "UPSTREAM_BASE": base,
        "PREVIOUS_RELEASE": git(*nearest) if merged else "",
    }
    span = f"{git('rev-parse', f'{base}^{{commit}}')}..HEAD"
    cliff = SCRIPTS.parent / "cliff.toml"
    run(
        *("git-cliff", "--config", cliff, "--offline", "--tag", tag),
        *("--output", path, span),
        env=env,
    )


def prepare() -> None:
    """Package and smoke-test the build of HEAD, which `just build` made."""
    require_clean()
    base = checked_base()
    tags = fork_tags()
    if done := set(git("tag", "--points-at", "HEAD").split()) & set(tags):
        sys.exit(f"error: HEAD is already released as {', '.join(done)}")
    tag = next_tag(base, tags)
    folder = DIST / tag
    shutil.rmtree(folder, ignore_errors=True)
    folder.mkdir(parents=True)
    wheel = build_wheel(folder, wheel_version(tag))
    build_conda(folder, wheel_version(tag))
    smoke(folder, wheel)
    write_notes(folder / "notes.md", tag, base, tags)
    # publish finds the folder by its commit.
    (folder / "commit").write_text(git("rev-parse", "HEAD") + "\n", newline="\n")
    print(
        f"Prepared {folder}. Edit its notes.md, push HEAD, then run release.py publish"
    )


def publish() -> None:
    """Publish the release prepared for HEAD with its reviewed notes."""
    head = git("rev-parse", "HEAD")
    found = [p.parent for p in DIST.glob("*/commit") if p.read_text().strip() == head]
    if len(found) != 1:
        sys.exit(f"error: expected one release in {DIST} for HEAD, found {len(found)}")
    (folder,) = found
    tag = folder.name
    tags = fork_tags()
    if tag in tags:
        sys.exit(f"error: {tag} is already released; prepare again")
    # GitHub cannot tag a commit that it does not have.
    output("gh", "api", f"repos/{FORK_REPO}/commits/{head}", "--jq", ".sha")
    # gh uploads to a draft and publishes it once every file has arrived.
    latest = str(takes_latest(tag, tags)).lower()
    run(
        *("gh", "release", "create", tag, "-R", FORK_REPO, "--target", head),
        *("--title", tag, "--notes-file", folder / "notes.md", f"--latest={latest}"),
        f"--prerelease={str('-dev' in tag).lower()}",
        *sorted([*folder.glob("ttnn-*.whl"), *folder.glob("tt-metal-*.conda")]),
    )


def main() -> None:
    """Run one release step."""
    parser = argparse.ArgumentParser(description=__doc__.splitlines()[0])
    parser.add_argument("command", choices=("prepare", "publish"))
    args = parser.parse_args()
    try:
        prepare() if args.command == "prepare" else publish()
    except subprocess.CalledProcessError as error:
        sys.exit(f"error: {' '.join(map(str, error.cmd))} failed")


if __name__ == "__main__":
    main()
