import pytest
import release

TAGS = [
    "v0.81.1-conda.9",
    "v0.82.0-conda.2",
    "v0.82.0-conda.10",
    "v0.83.0-dev20261121-conda.1",
]


@pytest.mark.parametrize(
    ("base", "expected"),
    [
        ("v0.82.0", "v0.82.0-conda.11"),
        ("v0.83.0", "v0.83.0-conda.1"),
        ("v0.83.0-dev20261121", "v0.83.0-dev20261121-conda.2"),
    ],
)
def test_next_tag_follows_the_releases_on_the_base(base: str, expected: str) -> None:
    assert release.next_tag(base, TAGS) == expected


def test_wheel_version_is_pep_440() -> None:
    version = release.wheel_version("v0.83.0-dev20261121-conda.1")
    assert version == "0.83.0.dev20261121+conda.1"


@pytest.mark.parametrize(
    ("tag", "expected"),
    [
        ("v0.82.0-conda.11", True),
        # A backfilled release and a nightly leave the label alone.
        ("v0.81.1-conda.10", False),
        ("v0.84.0-dev20261221-conda.1", False),
    ],
)
def test_only_the_newest_stable_release_takes_latest(
    tag: str, *, expected: bool
) -> None:
    assert release.takes_latest(tag, TAGS) is expected
