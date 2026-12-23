import pytest
import sync

OLD = "https://github.com/Stanley5249/ttsim/releases/download/v1.15.1-conda.3/"
MANIFEST = (
    '[workspace]\nname = "tt-metal"\nversion = "0.83.0.dev20261121"\n\n'
    "[feature.runtime.dependencies]\n"
    f'ttsim = {{ url = "{OLD}ttsim-1.15.1%2Bconda.3-0.conda", sha256 = "b" }}\n'
)


@pytest.mark.parametrize(
    ("channel", "tags", "expected"),
    [
        # Release candidates and -dev tags never reach stable.
        (
            "stable",
            ["v0.82.0", "v0.83.0-rc1", "v0.83.0-dev20261121", "v0.81.1"],
            "v0.82.0",
        ),
        (
            "main",
            ["v0.82.0", "v0.83.0-dev20261108", "v0.83.0-dev20261121", "v0.83.0-rc1"],
            "v0.83.0-dev20261121",
        ),
        # Versions compare as numbers, not as strings.
        ("stable", ["v0.9.0", "v0.10.0"], "v0.10.0"),
    ],
)
def test_latest_tag_takes_the_newest_of_the_channels_line(
    channel: str, tags: list[str], expected: str
) -> None:
    assert sync.latest_tag(channel, tags) == expected


@pytest.mark.parametrize("tag", ["v0.83.0-dev20261130", "v0.82.1"])
def test_the_recorded_base_round_trips(tag: str) -> None:
    assert sync.recorded_base(sync.record_base(MANIFEST, tag)) == tag


def test_pin_ttsim_replaces_the_build() -> None:
    assert sync.pins_ttsim(MANIFEST, "v1.15.1")
    pinned = sync.pin_ttsim(MANIFEST, "v1.17.1-conda.1", "e" * 64)
    assert '/v1.17.1-conda.1/ttsim-1.17.1%2Bconda.1-0.conda", sha256 = "eee' in pinned
    assert sync.pins_ttsim(pinned, "v1.17.1")
    assert not sync.pins_ttsim(pinned, "v1.17")


def test_exposed_workflows_lists_active_and_unregistered_inherited_ones() -> None:
    paths = [f".github/workflows/{n}.yaml" for n in ("fork-checks", "build", "new")]
    disabled = [".github/workflows/build.yaml"]
    assert sync.exposed_workflows(paths, disabled) == [".github/workflows/new.yaml"]
