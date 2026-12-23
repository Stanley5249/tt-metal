# /// script
# requires-python = ">=3.12"
# dependencies = []
# ///
"""Merge upstream and the fork branch into the checked-out channel.

merge takes the channel's latest upstream tag, or --tag, pins the ttsim build
for upstream's ttsim version, records the tag in pixi.toml, and merges the fork
branch. It builds nothing and pushes nothing. After a merge conflict, commit the
resolution and run it again.

check-infra fails when a fork-owned path differs from the fork commit that the
channel merged last. link-ttsim puts this tree's SOC descriptors beside the
ttsim libraries of the default environment.
"""

import argparse
import json
import os
import re
import subprocess
import sys
import tomllib
from pathlib import Path
from urllib.parse import quote

FORK_REPO = "Stanley5249/tt-metal"
UPSTREAM_REPO = "tenstorrent/tt-metal"
TTSIM_REPO = "Stanley5249/ttsim"
MANIFEST = Path("pixi.toml")
# Each channel merges the upstream line of the same name. Release candidates
# match neither pattern.
CHANNEL_TAGS = {
    "stable": re.compile(r"v\d+\.\d+\.\d+"),
    "main": re.compile(r"v\d+\.\d+\.\d+-dev\d+"),
}
FORK_WORKFLOWS = ".github/workflows/fork-"
# UMD reads soc_descriptor.yaml beside the ttsim library, and the package ships
# none. This tree owns the descriptors, because real hardware reads them too.
SOC_DESCRIPTORS = {"wh": "wormhole_b0_80_arch.yaml", "bh": "blackhole_140_arch.yaml"}


# Arguments are fixed tool names and values from git, GitHub, and the
# repository, never a shell. The tools come from PATH.


def run(
    *args: str | Path, env: dict[str, str] | None = None, cwd: Path | None = None
) -> None:
    """Run a command with its output on the terminal."""
    subprocess.run(args, env=env, cwd=cwd, check=True)  # noqa: S603


def output(*args: str | Path, env: dict[str, str] | None = None) -> str:
    """Run a command and return its output. Errors stay on the terminal."""
    return subprocess.run(  # noqa: S603
        args, env=env, check=True, stdout=subprocess.PIPE, text=True
    ).stdout.strip()


def git(*args: str) -> str:
    """Run git and return its output."""
    return output("git", *args)


def is_ancestor(commit: str, descendant: str) -> bool:
    """Whether commit is in descendant's history."""
    command = ["git", "merge-base", "--is-ancestor", commit, descendant]
    return subprocess.run(command, check=False).returncode == 0  # noqa: S603


def activated(environment: str, **variables: str) -> dict[str, str]:
    """Return the variables that pixi run would set for environment.

    Callers start the environment's binaries directly with these, instead of
    nesting pixi run, so they own the process they start.
    """
    base = os.environ | variables
    hook = output(
        "pixi", "shell-hook", "--locked", "-e", environment, "--json", env=base
    )
    return base | json.loads(hook)["environment_variables"]


def require_clean() -> None:
    """Refuse uncommitted changes; the merge aligns submodules itself."""
    if git("status", "--porcelain", "--ignore-submodules=all"):
        sys.exit("error: commit or stash your changes first")


def version_key(tag: str) -> list[int]:
    """Order tags of one channel by their numbers."""
    return [int(number) for number in re.findall(r"\d+", tag)]


def latest_tag(channel: str, tags: list[str]) -> str:
    """Pick the newest upstream tag of the channel's line."""
    return max(filter(CHANNEL_TAGS[channel].fullmatch, tags), key=version_key)


def recorded_base(manifest: str) -> str:
    """Read the upstream tag that pixi.toml records as the base.

    git describe cannot name it: upstream's commit dates are out of order, so it
    can prefer an older tag over the one that was merged.
    """
    version = tomllib.loads(manifest)["workspace"]["version"]
    return "v" + version.replace(".dev", "-dev")


def record_base(manifest: str, tag: str) -> str:
    """Return pixi.toml with tag as its recorded base, in PEP 440 spelling."""
    line = f'version = "{tag.removeprefix("v").replace("-dev", ".dev")}"'
    return re.sub(r'(?m)^version = ".*"$', line, manifest, count=1)


def pins_ttsim(manifest: str, version: str) -> bool:
    """Whether pixi.toml pins a patched build of upstream's ttsim version."""
    return f"/{TTSIM_REPO}/releases/download/{version}-conda." in manifest


def pin_ttsim(manifest: str, tag: str, sha256: str) -> str:
    """Return pixi.toml pinned to a ttsim build."""
    # conda spells -conda.N as +conda.N.
    package = f"ttsim-{tag.removeprefix('v').replace('-conda.', '+conda.')}-0.conda"
    url = f"https://github.com/{TTSIM_REPO}/releases/download/{tag}/{quote(package)}"
    line = f'ttsim = {{ url = "{url}", sha256 = "{sha256}" }}'
    updated, count = re.subn(r"(?m)^ttsim = \{.*\}$", line, manifest)
    if count != 1:
        sys.exit(f"error: {MANIFEST} needs one ttsim pin line, found {count}")
    return updated


def ttsim_build(version: str) -> tuple[str, str]:
    """Find the newest patched build of an upstream ttsim version and its sha256."""
    listed = output(
        *("gh", "release", "list", "-R", TTSIM_REPO, "-L", "100"),
        *("--exclude-drafts", "--exclude-pre-releases"),
        *("--json", "tagName", "--jq", ".[].tagName"),
    )
    builds = [t for t in listed.split() if t.startswith(f"{version}-conda.")]
    if not builds:
        sys.exit(
            f"error: {TTSIM_REPO} has no {version}-conda.N; its daily job builds a new "
            f"upstream release, or run its release workflow with tag {version}"
        )
    tag = max(builds, key=version_key)
    digest = output(
        *("gh", "release", "view", tag, "-R", TTSIM_REPO, "--json", "assets"),
        *("--jq", '.assets[] | select(.name | endswith(".conda")) | .digest'),
    )
    return tag, digest.removeprefix("sha256:")


def exposed_workflows(paths: list[str], disabled: list[str]) -> list[str]:
    """Return the inherited workflows that a push or a tag could run.

    GitHub registers a new workflow as active when a push brings it.
    """
    return [p for p in paths if not p.startswith(FORK_WORKFLOWS) and p not in disabled]


def warn_workflows() -> None:
    """List inherited workflows to disable; their runs once got Actions blocked."""
    listed = output(
        *("gh", "workflow", "list", "-R", FORK_REPO, "--all", "-L", "1000"),
        *("--json", "path,state", "--jq", '.[] | select(.state != "active") | .path'),
    )
    paths = git("ls-files", ".github/workflows/*.yaml", ".github/workflows/*.yml")
    if exposed := exposed_workflows(paths.splitlines(), listed.splitlines()):
        print("Disable these inherited workflows when you push:", *exposed, sep="\n  ")


def merge(tag: str | None, fork: str) -> None:
    """Merge an upstream tag and the fork branch into the checked-out channel."""
    channel = git("branch", "--show-current")
    if channel not in CHANNEL_TAGS:
        sys.exit("error: check out stable or main")
    require_clean()
    if tag is None:
        listed = output(
            *("gh", "release", "list", "-R", UPSTREAM_REPO, "-L", "100"),
            *("--exclude-drafts", "--json", "tagName", "--jq", ".[].tagName"),
        )
        tag = latest_tag(channel, listed.split())
    elif not CHANNEL_TAGS[channel].fullmatch(tag):
        sys.exit(f"error: {tag} is not an upstream {channel} tag")
    git("fetch", "-q", "--no-tags", "upstream", "tag", tag)
    base = recorded_base(MANIFEST.read_text())
    if not is_ancestor(base, tag):
        sys.exit(f"error: {tag} is not a forward upgrade from {base}")

    # Find the build before merging, so a missing one leaves no merge behind.
    ttsim = git("show", f"{tag}:tt_metal/ttsim-version")
    build = None if pins_ttsim(MANIFEST.read_text(), ttsim) else ttsim_build(ttsim)
    run("git", "merge", "--no-stat", "-m", f"Merge upstream {tag} into {channel}", tag)
    git("submodule", "sync", "--quiet", "--recursive")
    run("git", "submodule", "update", "--init", "--recursive")
    manifest = record_base(MANIFEST.read_text(), tag)
    if build:
        manifest = pin_ttsim(manifest, *build)
    if manifest != MANIFEST.read_text():
        MANIFEST.write_text(manifest, newline="\n")
        # Resolving editable ttnn runs setup.py, which needs a version; pixi.lock
        # records none, so any version works.
        run("pixi", "lock", env=os.environ | {"SETUPTOOLS_SCM_PRETEND_VERSION": "0"})
        git(
            "commit",
            "-q",
            "-m",
            f"build: record upstream {tag}",
            "pixi.toml",
            "pixi.lock",
        )
    run("git", "merge", "--no-stat", "-m", f"Merge fork into {channel}", fork)
    warn_workflows()
    print(f"{channel} holds {tag} and fork. Review, run just ci, then push:")
    print(f"  fork patches:  git diff {tag} HEAD -- . ':!fork' ':!pixi.*'")
    print(f"  upstream:      git diff {base} {tag}")


def check_infra(fork: str) -> None:
    """Fail when fork-owned paths differ from the last merged fork commit."""
    base = git("merge-base", "HEAD", fork)
    owned = git("ls-tree", "-r", "--name-only", base).splitlines()
    # New files under fork-owned paths count too, not only the files fork has.
    paths = [*owned, "fork", f"{FORK_WORKFLOWS}*"]
    if changed := git("diff", "--name-status", base, "HEAD", "--", *paths):
        sys.exit(f"error: change these on the fork branch and merge it:\n{changed}")


def link_ttsim(environment: str) -> None:
    """Link this tree's SOC descriptors beside the environment's ttsim libraries."""
    prefix = Path(activated(environment)["CONDA_PREFIX"])
    for arch, name in SOC_DESCRIPTORS.items():
        link = prefix / "lib/ttsim" / arch / "soc_descriptor.yaml"
        link.unlink(missing_ok=True)
        link.symlink_to(Path.cwd() / "tt_metal/soc_descriptors" / name)


def main() -> None:
    """Run one sync command."""
    parser = argparse.ArgumentParser(description=__doc__.splitlines()[0])
    commands = parser.add_subparsers(dest="command", required=True)
    merging = commands.add_parser("merge", help="merge upstream and the fork branch")
    merging.add_argument("--tag", help="exact upstream tag instead of the latest")
    checking = commands.add_parser(
        "check-infra", help="check fork-owned paths against the fork branch"
    )
    for sub in (merging, checking):
        # The full ref, because the channels also have a folder named fork.
        sub.add_argument(
            "--fork", default="refs/heads/fork", help="CI passes origin/fork"
        )
    commands.add_parser("link-ttsim", help="link the SOC descriptors beside ttsim")
    args = parser.parse_args()
    try:
        if args.command == "merge":
            merge(args.tag, args.fork)
        elif args.command == "check-infra":
            check_infra(args.fork)
        else:
            link_ttsim("default")
    except subprocess.CalledProcessError as error:
        sys.exit(f"error: {' '.join(map(str, error.cmd))} failed")


if __name__ == "__main__":
    main()
